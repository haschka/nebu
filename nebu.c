/*
 * nebu - a minimal spreadsheet for X11
 *
 * Port of Devine Lu Linvega's Nebu (Uxntal) to C, X11, cairo and pango.
 * Cells hold text, numbers or a range formula of the form
 *
 *     A0:B3op      op is one of  + - * / = ! > < # "   (default +)
 *
 * Files are plain CSV (or TSV when the name ends in .tsv).
 *
 * MIT License, see LICENSE.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xresource.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>
#include <cairo-xlib.h>
#include <cairo.h>
#include <pango/pangocairo.h>

/* ------------------------------------------------------------------ config */

#define COLS 26     /* A .. Z                    */
#define ROWS 10000  /* 0 .. 9999                 */
#define MAX_DEPTH 20000 /* formula nesting limit */
#define DEFAULT_FONT "DejaVu Sans Mono 8"

typedef struct { double r, g, b, a; } Color;
#define RGB(h) { ((h) >> 16 & 0xff) / 255.0, ((h) >> 8 & 0xff) / 255.0, ((h) & 0xff) / 255.0, 1 }
#define RGBA(h, al) { ((h) >> 16 & 0xff) / 255.0, ((h) >> 8 & 0xff) / 255.0, ((h) & 0xff) / 255.0, al }

/* the palette of nebu, pinsel, veda, xfiles, netglobe and ~/.Xresources (INTERFACE.md) */
static const Color
	c_bg       = RGB(0x000000),
	c_fg       = RGB(0xffffff),
	c_text     = RGB(0xe6e6e6),
	c_dim      = RGB(0x7a7a7a),
	c_grid     = RGB(0x1c1c1c),
	c_hdr_bg   = RGB(0x101010),
	c_hdr_sel  = RGB(0x0f2a38),
	c_accent   = RGB(0x66ccff),
	c_sel_fill = RGBA(0x66ccff, 0.16),
	c_region   = RGB(0x245a75),
	c_warn     = RGB(0xffff66),
	c_ref_fill = RGBA(0xffff66, 0.08),
	c_error    = RGB(0xff6666),
	c_ok       = RGB(0x66ff66),
	c_magenta  = RGB(0xcc66ff);

#define c_ref c_warn    /* the range a formula reads    */
#define c_dir c_magenta /* directories in a listing     */

/* ------------------------------------------------------------------- model */

enum { V_EMPTY, V_NUM, V_STR, V_ERR };

typedef struct { int t; double n; const char *s; } Val;
typedef struct { int ax, ay, bx, by; char op; } Rect;
typedef struct { unsigned gen; int busy; Val v; char *own; } Memo;

static char *cells[ROWS][COLS];
static Memo memo[ROWS][COLS];
static unsigned gen = 1;
static int depth;

static char path[PATH_MAX] = "untitled.csv";
static int is_dir, dirty;

static const Val v_empty = { V_EMPTY, 0, NULL };

static Val vnum(double n) { Val v = { V_NUM, n, NULL }; return v; }
static Val vstr(const char *s) { Val v = { V_STR, 0, s }; return v; }
static Val verr(const char *s) { Val v = { V_ERR, 0, s }; return v; }

static void *
xmalloc(size_t n)
{
	void *p = malloc(n);
	if(!p) { perror("nebu"); exit(1); }
	return p;
}

static void *
xrealloc(void *p, size_t n)
{
	if(!(p = realloc(p, n))) { perror("nebu"); exit(1); }
	return p;
}

static char *
xstrdup(const char *s)
{
	size_t n = strlen(s) + 1;
	return memcpy(xmalloc(n), s, n);
}

/* undo: every change of a cell is logged with what the cell held before; the changes of
 * one command (or of one stretch of typing in a cell) share a group and are undone together */
typedef struct { int x, y; char *old; unsigned grp; } Change;
typedef struct { Change *v; size_t n, cap; } Log;
static Log undo_log, redo_log;
static unsigned undo_grp = 1;
static int undo_off;           /* loading a file is not a change */
static Log *undo_into = &undo_log;

static void
log_push(Log *l, int x, int y, const char *old, unsigned grp)
{
	if(l->n == l->cap) l->v = xrealloc(l->v, (l->cap = l->cap * 2 + 256) * sizeof *l->v);
	l->v[l->n].x = x, l->v[l->n].y = y, l->v[l->n].grp = grp;
	l->v[l->n++].old = old ? xstrdup(old) : NULL;
}

static void
log_clear(Log *l)
{
	while(l->n) free(l->v[--l->n].old);
}

static void
set_cell(int x, int y, const char *s)
{
	if(x < 0 || y < 0 || x >= COLS || y >= ROWS) return;
	if(!s || !*s) {
		if(!cells[y][x]) return;
		if(!undo_off) log_push(undo_into, x, y, cells[y][x], undo_grp);
		free(cells[y][x]);
		cells[y][x] = NULL;
	} else {
		if(cells[y][x] && !strcmp(cells[y][x], s)) return;
		if(!undo_off) log_push(undo_into, x, y, cells[y][x], undo_grp);
		free(cells[y][x]);
		cells[y][x] = xstrdup(s);
	}
	if(!undo_off && undo_into == &undo_log) log_clear(&redo_log); /* a new change forgets the redo */
	gen++;
	dirty = 1;
}

static void
clear_all(void)
{
	for(int y = 0; y < ROWS; y++)
		for(int x = 0; x < COLS; x++) {
			free(cells[y][x]);
			cells[y][x] = NULL;
		}
	log_clear(&undo_log);
	log_clear(&redo_log);
	gen++;
}

/* bounding box of used cells, returns 0 when sheet is empty */
static int
used_bounds(int *w, int *h)
{
	*w = *h = 0;
	for(int y = 0; y < ROWS; y++)
		for(int x = 0; x < COLS; x++)
			if(cells[y][x]) {
				if(x + 1 > *w) *w = x + 1;
				*h = y + 1;
			}
	return *h > 0;
}

/* ----------------------------------------------------------------- parsing */

/*
 * Digit scripts: 0 is 0-9, 1 is Arabic-Indic (U+0660..0669), 2 is Extended
 * Arabic-Indic (U+06F0..06F9, Persian and Urdu). Both Arabic scripts may use
 * the Arabic decimal separator U+066B. to_ascii() rewrites a number written in
 * any one script to plain ascii and reports the script; mixing digit scripts
 * in one number is refused so that typos do not silently become numbers.
 */
static int
to_ascii(const char *s, char *out, size_t cap, int *script)
{
	int found = -1;
	size_t n = 0;
	for(const unsigned char *p = (const unsigned char *)s; *p; n++) {
		int d = -1, sc = 0;
		char c;
		if(n + 1 >= cap) return 0;
		if(p[0] == 0xd9 && p[1] >= 0xa0 && p[1] <= 0xa9) d = p[1] - 0xa0, sc = 1;
		else if(p[0] == 0xdb && p[1] >= 0xb0 && p[1] <= 0xb9) d = p[1] - 0xb0, sc = 2;
		else if(p[0] == 0xd9 && p[1] == 0xab) { out[n] = '.', p += 2; continue; }
		else if(p[0] >= 0x80) return 0;
		else if(isdigit(p[0])) d = p[0] - '0';
		if(d < 0) { c = (char)*p++; out[n] = c; continue; }
		if(found >= 0 && found != sc) return 0;
		found = sc;
		out[n] = (char)('0' + d);
		p += sc ? 2 : 1;
	}
	out[n] = 0;
	*script = found < 0 ? 0 : found;
	return 1;
}

/* format an ascii number in the given digit script */
static const char *
in_script(const char *num, int script)
{
	static char buf[192];
	char *o = buf;
	if(!script) return num;
	for(; *num && o < buf + sizeof buf - 3; num++) {
		if(isdigit((unsigned char)*num)) {
			*o++ = script == 1 ? (char)0xd9 : (char)0xdb;
			*o++ = (char)((script == 1 ? 0xa0 : 0xb0) + (*num - '0'));
		} else if(*num == '.')
			*o++ = (char)0xd9, *o++ = (char)0xab;
		else
			*o++ = *num;
	}
	*o = 0;
	return buf;
}

static int
parse_number(const char *in, double *out)
{
	char buf[512], *s = buf;
	const char *p;
	int digits = 0, script;
	if(!to_ascii(in, buf, sizeof buf, &script)) return 0;
	while(*s == ' ') s++;
	p = s;
	if(*p == '+' || *p == '-') p++;
	while(isdigit((unsigned char)*p)) p++, digits++;
	if(*p == '.')
		for(p++; isdigit((unsigned char)*p); p++) digits++;
	if(!digits) return 0;
	if(*p == 'e' || *p == 'E') {
		const char *q = p + 1;
		if(*q == '+' || *q == '-') q++;
		if(!isdigit((unsigned char)*q)) return 0;
		while(isdigit((unsigned char)*q)) q++;
		p = q;
	}
	while(*p == ' ') p++;
	if(*p) return 0;
	*out = strtod(s, NULL);
	return isfinite(*out);
}

/* digit script a number cell is written in (0 for 0-9) */
static int
number_script(const char *s)
{
	char buf[128];
	int script;
	return to_ascii(s, buf, sizeof buf, &script) ? script : 0;
}

static int
parse_ref(const char **pp, int *x, int *y)
{
	const char *p = *pp;
	int c = toupper((unsigned char)*p);
	long v = 0;
	if(c < 'A' || c >= 'A' + COLS) return 0;
	if(!isdigit((unsigned char)*++p)) return 0;
	for(; isdigit((unsigned char)*p); p++)
		if((v = v * 10 + (*p - '0')) >= ROWS) return 0;
	*x = c - 'A', *y = (int)v, *pp = p;
	return 1;
}

static int
parse_formula(const char *s, Rect *r)
{
	int ax, ay, bx, by;
	if(!s) return 0;
	while(*s == ' ') s++;
	if(!parse_ref(&s, &ax, &ay) || *s++ != ':' || !parse_ref(&s, &bx, &by))
		return 0;
	r->op = '+';
	if(*s && strchr("+-*/=!><#\"", *s)) r->op = *s++;
	while(*s == ' ') s++;
	if(*s) return 0;
	r->ax = ax < bx ? ax : bx, r->bx = ax < bx ? bx : ax;
	r->ay = ay < by ? ay : by, r->by = ay < by ? by : ay;
	return 1;
}

static void
fmt_ref(char *buf, size_t n, int x, int y)
{
	snprintf(buf, n, "%c%d", 'A' + x, y);
}

static void
fmt_rect(char *buf, size_t n, int ax, int ay, int bx, int by)
{
	snprintf(buf, n, "%c%d:%c%d", 'A' + ax, ay, 'A' + bx, by);
}

static const char *
fmt_num(double n)
{
	static char buf[64];
	if(n == 0) n = 0; /* no "-0" */
	snprintf(buf, sizeof buf, "%.12g", n);
	return buf;
}

/* -------------------------------------------------------------- evaluation */

static Val eval_cell(int x, int y);
static const char *cell_text(int x, int y, int *kind);

static int
num_eq(double a, double b)
{
	return fabs(a - b) <= 1e-12 * fmax(1.0, fmax(fabs(a), fabs(b)));
}

static int
val_cmp(Val a, Val b)
{
	if(a.t == V_NUM && b.t == V_NUM)
		return num_eq(a.n, b.n) ? 0 : a.n < b.n ? -1 : 1;
	if(a.t == V_STR && b.t == V_STR) {
		int c = strcmp(a.s, b.s);
		return (c > 0) - (c < 0);
	}
	return a.t == V_NUM ? -1 : 1; /* numbers sort before text */
}

static Val
eval_range(const Rect *r, Memo *m)
{
	char op = r->op;
	Val prev = v_empty;
	double acc = 0;
	int have = 0, ok = 1, count = 0;
	char *str = NULL;
	size_t len = 0;
	FILE *f = op == '"' ? open_memstream(&str, &len) : NULL;

	for(int y = r->ay; y <= r->by; y++)
		for(int x = r->ax; x <= r->bx; x++) {
			Val v = eval_cell(x, y);
			if(v.t == V_EMPTY) continue;
			if(v.t == V_ERR) {
				if(f) fclose(f), free(str);
				return v;
			}
			count++;
			switch(op) {
			case '"':
				{ int k; fputs(cell_text(x, y, &k), f); } /* as displayed */
				break;
			case '#': break;
			case '=': case '!': case '>': case '<':
				if(prev.t != V_EMPTY) {
					int c = val_cmp(prev, v);
					ok &= op == '=' ? c == 0 : op == '!' ? c != 0 : op == '>' ? c > 0 : c < 0;
				}
				prev = v;
				break;
			default:
				if(v.t != V_NUM) break; /* text is ignored by arithmetic */
				if(!have) { acc = v.n, have = 1; break; }
				switch(op) {
				case '-': acc -= v.n; break;
				case '*': acc *= v.n; break;
				case '/':
					if(v.n == 0) return verr("#DIV/0");
					acc /= v.n;
					break;
				default: acc += v.n;
				}
				if(!isfinite(acc)) return verr("#NUM");
			}
		}
	switch(op) {
	case '"':
		fclose(f);
		free(m->own);
		m->own = str;
		return vstr(str);
	case '#': return vnum(count);
	case '=': case '!': case '>': case '<': return vnum(ok);
	default: return vnum(acc);
	}
}

static Val
eval_cell(int x, int y)
{
	const char *s = cells[y][x];
	Memo *m = &memo[y][x];
	Rect r;
	double d;
	Val v;
	if(!s) return v_empty;
	if(!parse_formula(s, &r))
		return parse_number(s, &d) ? vnum(d) : vstr(s);
	if(m->busy) return verr("#CYCLE");
	if(m->gen == gen) return m->v;
	if(depth >= MAX_DEPTH) return verr("#DEPTH");
	m->busy = 1, depth++;
	v = eval_range(&r, m);
	m->busy = 0, depth--;
	m->gen = gen, m->v = v;
	return v;
}

/* value as display text; *kind receives V_* */
static const char *
cell_text(int x, int y, int *kind)
{
	Val v = eval_cell(x, y);
	*kind = v.t;
	switch(v.t) {
	case V_NUM: { /* typed numbers keep their digit script, results use 0-9 */
		Rect r;
		const char *raw = cells[y][x];
		if(raw && !parse_formula(raw, &r)) return in_script(fmt_num(v.n), number_script(raw));
		return fmt_num(v.n);
	}
	case V_EMPTY: return "";
	default: return v.s;
	}
}

/* --------------------------------------------------------------- csv / tsv */

static char
sep_for(const char *p)
{
	size_t n = strlen(p);
	return n >= 4 && !strcasecmp(p + n - 4, ".tsv") ? '\t' : ',';
}

static void
put_field(FILE *f, const char *s, char sep)
{
	if(!s) return;
	/* quote when needed; a leading BOM would be taken for a file header */
	if(!strchr(s, sep) && !strpbrk(s, "\r\n") && s[0] != '"' && strncmp(s, "\xef\xbb\xbf", 3)) {
		fputs(s, f);
		return;
	}
	fputc('"', f);
	for(; *s; s++) {
		if(*s == '"') fputc('"', f);
		fputc(*s, f);
	}
	fputc('"', f);
}

static void
write_grid(FILE *f, int x0, int y0, int x1, int y1, char sep, int values)
{
	for(int y = y0; y <= y1; y++) {
		for(int x = x0; x <= x1; x++) {
			int k;
			put_field(f, values ? cell_text(x, y, &k) : cells[y][x], sep);
			if(x < x1) fputc(sep, f);
		}
		fputc('\n', f);
	}
}

/* parse buf into the grid at (x0,y0); returns number of dropped fields */
static int
read_grid(const char *p, size_t len, int x0, int y0, char sep, int *w, int *h)
{
	const char *end = p + len;
	char *field = xmalloc(len + 1);
	int x = 0, y = 0, dropped = 0;
	*w = *h = 0;
	if(len >= 3 && !memcmp(p, "\xef\xbb\xbf", 3)) p += 3;
	while(p < end) {
		size_t n = 0, quoted = 0;
		if(*p == '"') { /* quoted field, "" is an escaped quote */
			for(p++; p < end; p++) {
				if(*p == '"') {
					if(p + 1 < end && p[1] == '"') p++;
					else { p++; break; }
				}
				field[n++] = *p;
			}
			quoted = n;
		}
		while(p < end && *p != sep && *p != '\n') field[n++] = *p++;
		/* CR of a CRLF line end, but never one that was inside quotes */
		if(n > quoted && field[n - 1] == '\r' && (p == end || *p == '\n')) n--;
		field[n] = 0;
		if(x0 + x < COLS && y0 + y < ROWS) {
			set_cell(x0 + x, y0 + y, field);
			if(x + 1 > *w) *w = x + 1;
			*h = y + 1;
		} else if(n)
			dropped++;
		if(p < end && *p++ == sep) x++;
		else x = 0, y++;
	}
	free(field);
	return dropped;
}

static char *
slurp(const char *name, size_t *len)
{
	FILE *f = fopen(name, "rb");
	char *buf = NULL;
	size_t cap = 0, n;
	*len = 0;
	if(!f) return NULL;
	for(;;) {
		if(*len + 65536 > cap) buf = xrealloc(buf, cap = cap * 2 + 65536);
		n = fread(buf + *len, 1, cap - *len, f);
		*len += n;
		if(feof(f) || ferror(f)) break;
	}
	if(ferror(f)) { /* never hand out a partial file: saving it would lose data */
		int err = errno;
		fclose(f);
		free(buf);
		errno = err ? err : EIO;
		return NULL;
	}
	fclose(f);
	return buf;
}


/* ---------------------------------------------------------------- ui state */

static Display *dpy;
static Window win;
static int scr, win_w = 1100, win_h = 800;
static cairo_surface_t *surface;
static PangoContext *pctx;
static PangoLayout *layout;
static XIC xic;
static Cursor cur_arrow, cur_resize;
static Atom a_clipboard, a_utf8, a_targets, a_text, a_prop, a_wm_delete, a_net_name, a_net_icon;

static double dpi = 96, ui_scale = 1, line_h, char_w, pad, row_h, bar_h, rowhdr_w, lw = 1;
static double col_w[COLS];
static double col_u[COLS];  /* a column's width in digit widths, unrounded: text scale keeps it */
static const char *font_name = DEFAULT_FONT;
static int focused;            /* the window has the keyboard: the top bar is drawn in the accent */

static int cx, cy, ax_, ay_;   /* cursor and anchor */
static int mark_on;            /* C-SPC: motion extends the selection */
static int shift_sel;          /* the key was S-<key>, translated to <key>: motion extends */
static int scroll_x, scroll_y;
static int dragging, resizing = -1;
static double resize_x0, resize_w0;
static char message[512];
static const Color *message_color = &c_dim;
static double message_time;
static int confirm, confirmed; /* pending destructive action, see guard() */
static char this_keys[96];     /* the keys of the command that runs */
static char *clip;             /* our CLIPBOARD contents */
static int paste_into;         /* a pasted clipboard goes into: 0 the grid, 1 the text being edited */
static int running = 1;
static int help_open;
static double help_scroll;
static char pending[64];       /* a prefix key typed: C-x, C-c, C-h, M-g */
static int describing;         /* C-h k: the next key is described, not run */

#define SX (cx < ax_ ? cx : ax_)
#define EX (cx < ax_ ? ax_ : cx)
#define SY (cy < ay_ ? cy : ay_)
#define EY (cy < ay_ ? ay_ : cy)

static double
now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void
msg(const Color *c, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(message, sizeof message, fmt, ap);
	va_end(ap);
	message_color = c;
	message_time = now();
}

/* replace $HOME by ~ */
static const char *
tilde(const char *p)
{
	static char buf[PATH_MAX];
	const char *home = getenv("HOME");
	size_t n = home ? strlen(home) : 0;
	if(n > 1 && !strncmp(p, home, n) && (p[n] == '/' || !p[n]))
		snprintf(buf, sizeof buf, "~%s", p + n);
	else
		snprintf(buf, sizeof buf, "%s", p);
	return buf;
}

static const char *pretty_path(void) { return tilde(path); }

static void
update_title(void)
{
	char t[PATH_MAX + 32];
	if(!dpy) return;
	snprintf(t, sizeof t, "nebu - %s%s", pretty_path(), dirty ? " *" : "");
	XStoreName(dpy, win, t);
	XChangeProperty(dpy, win, a_net_name, a_utf8, 8, PropModeReplace,
		(unsigned char *)t, (int)strlen(t));
}

/* -------------------------------------------------------------- file logic */

static void
absolutize(const char *in, char *out)
{
	char tmp[PATH_MAX * 2], dir[PATH_MAX], *slash;
	if(in[0] == '~' && (in[1] == '/' || !in[1]) && getenv("HOME"))
		snprintf(tmp, sizeof tmp, "%s%s", getenv("HOME"), in + 1);
	else
		snprintf(tmp, sizeof tmp, "%s", in);
	if(realpath(tmp, out)) return;
	/* file may not exist yet: resolve its directory */
	if((slash = strrchr(tmp, '/'))) {
		*slash = 0;
		if(realpath(*tmp ? tmp : "/", dir)) {
			snprintf(out, PATH_MAX, "%s/%s", strcmp(dir, "/") ? dir : "", slash + 1);
			return;
		}
		*slash = '/';
	} else if(getcwd(dir, sizeof dir)) {
		snprintf(out, PATH_MAX, "%s/%s", dir, tmp);
		return;
	}
	snprintf(out, PATH_MAX, "%s", tmp);
}

static int
dirent_cmp(const void *a, const void *b)
{
	const char *x = *(char *const *)a, *y = *(char *const *)b;
	int dx = x[strlen(x) - 1] == '/', dy = y[strlen(y) - 1] == '/';
	if(dx != dy) return dy - dx;
	return strcmp(x, y);
}

static void
load_dir(void)
{
	DIR *d = opendir(path);
	struct dirent *e;
	char **names = NULL, full[PATH_MAX * 2];
	size_t n = 0, cap = 0;
	struct stat st;
	if(!d) { msg(&c_error, "cannot open %s: %s", pretty_path(), strerror(errno)); return; }
	while((e = readdir(d))) {
		if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		snprintf(full, sizeof full, "%s/%s", path, e->d_name);
		if(n == cap) names = xrealloc(names, (cap = cap * 2 + 64) * sizeof *names);
		names[n] = xmalloc(strlen(e->d_name) + 2);
		sprintf(names[n++], "%s%s", e->d_name, !stat(full, &st) && S_ISDIR(st.st_mode) ? "/" : "");
	}
	closedir(d);
	if(n) qsort(names, n, sizeof *names, dirent_cmp);
	set_cell(0, 0, "../");
	for(size_t i = 0; i < n; i++) {
		if(i + 1 < ROWS) {
			set_cell(0, (int)i + 1, names[i]);
			snprintf(full, sizeof full, "%s/%s", path, names[i]);
			if(names[i][strlen(names[i]) - 1] != '/' && !stat(full, &st))
				set_cell(1, (int)i + 1, fmt_num((double)st.st_size));
		}
		free(names[i]);
	}
	free(names);
}

static void
load(const char *p)
{
	struct stat st;
	char *buf;
	size_t len;
	int w, h;
	absolutize(p, path);
	clear_all();
	undo_off = 1;
	is_dir = !stat(path, &st) && S_ISDIR(st.st_mode);
	cx = cy = ax_ = ay_ = scroll_x = scroll_y = 0;
	mark_on = 0;
	message[0] = 0;
	if(is_dir)
		load_dir();
	else if((buf = slurp(path, &len))) {
		int dropped = read_grid(buf, len, 0, 0, sep_for(path), &w, &h);
		free(buf);
		if(dropped) msg(&c_error, "%d fields outside A0:%c%d were dropped", dropped, 'A' + COLS - 1, ROWS - 1);
	} else if(errno != ENOENT)
		msg(&c_error, "cannot read %s: %s", pretty_path(), strerror(errno));
	else
		msg(&c_dim, "new file");
	undo_off = 0;
	dirty = 0;
	update_title();
}

static int
save(void)
{
	char tmp[PATH_MAX + 16];
	int w, h, fd;
	FILE *f;
	struct stat st;
	if(is_dir) { msg(&c_error, "this is a directory listing - C-x C-w saves it as a file"); return 0; }
	snprintf(tmp, sizeof tmp, "%s.XXXXXX", path);
	if((fd = mkstemp(tmp)) < 0 || !(f = fdopen(fd, "w"))) {
		msg(&c_error, "cannot save: %s", strerror(errno));
		if(fd >= 0) close(fd), unlink(tmp);
		return 0;
	}
	h = 0;
	if(used_bounds(&w, &h)) write_grid(f, 0, 0, w - 1, h - 1, sep_for(path), 0);
	if(fflush(f) || ferror(f) || fsync(fd)) { /* e.g. disk full: keep the old file */
		msg(&c_error, "cannot save: %s", strerror(errno ? errno : EIO));
		fclose(f);
		unlink(tmp);
		return 0;
	}
	if(!stat(path, &st)) fchmod(fd, st.st_mode & 07777);
	else { mode_t m = umask(0); umask(m); fchmod(fd, 0666 & ~m); }
	if(fclose(f) || rename(tmp, path)) {
		msg(&c_error, "cannot save: %s", strerror(errno));
		unlink(tmp);
		return 0;
	}
	dirty = 0;
	msg(&c_ok, "saved %d rows to %s", h, pretty_path());
	update_title();
	return 1;
}

/* unsaved changes: destructive actions must be requested twice in a row */
static int
guard(int action)
{
	if(!dirty || confirmed == action) return 1;
	confirm = action;
	if(action == 'q') msg(&c_warn, "modified - %s again quits", *this_keys ? this_keys : "C-x C-c");
	else msg(&c_warn, "modified - %s again discards the changes", *this_keys ? this_keys : "the same key");
	return 0;
}

static void
base_dir(char *out)
{
	char *s;
	snprintf(out, PATH_MAX, "%s", path);
	if(!is_dir && (s = strrchr(out, '/'))) *(s == out ? s + 1 : s) = 0;
}

static int
target_of_cursor(char *out)
{
	int k;
	char dir[PATH_MAX], name[PATH_MAX];
	const char *t = cell_text(cx, cy, &k), *e;
	while(*t == ' ') t++;
	snprintf(name, sizeof name, "%s", t);
	e = name + strlen(name);
	while(e > name && e[-1] == ' ') e--;
	name[e - name] = 0;
	if(k == V_ERR || !*name) { msg(&c_error, "the cell holds no file name"); return 0; }
	if(name[0] == '/' || name[0] == '~')
		snprintf(out, PATH_MAX, "%s", name);
	else {
		base_dir(dir);
		snprintf(out, PATH_MAX, "%s/%s", dir, name);
	}
	return 1;
}

static void
open_cursor(int in_place)
{
	char target[PATH_MAX], abs[PATH_MAX];
	char *buf;
	size_t len;
	int w, h, dropped;
	struct stat st;
	if(!target_of_cursor(target)) return;
	if(!in_place) {
		if(guard('o')) load(target);
		return;
	}
	absolutize(target, abs);
	if(!stat(abs, &st) && S_ISDIR(st.st_mode)) { msg(&c_error, "cannot insert a directory"); return; }
	if(!(buf = slurp(abs, &len))) { msg(&c_error, "cannot read %s: %s", target, strerror(errno)); return; }
	dropped = read_grid(buf, len, cx, cy, sep_for(abs), &w, &h);
	free(buf);
	if(w && h) ax_ = cx + w - 1, ay_ = cy + h - 1;
	if(ax_ >= COLS) ax_ = COLS - 1;
	if(ay_ >= ROWS) ay_ = ROWS - 1;
	if(dropped) msg(&c_error, "%d fields did not fit and were dropped", dropped);
	else msg(&c_ok, "inserted %dx%d cells", w, h);
	update_title();
}

static void
open_parent(void)
{
	char dir[PATH_MAX];
	if(!guard('/')) return;
	if(is_dir) snprintf(dir, sizeof dir, "%s/..", path);
	else base_dir(dir);
	load(dir);
}

static void
new_sheet(void)
{
	char dir[PATH_MAX], p[PATH_MAX + 32];
	struct stat st;
	base_dir(dir);
	/* never pick a name that exists, so saving cannot overwrite a file */
	snprintf(p, sizeof p, "%s/untitled.csv", strcmp(dir, "/") ? dir : "");
	for(int i = 1; !stat(p, &st); i++)
		snprintf(p, sizeof p, "%s/untitled-%d.csv", strcmp(dir, "/") ? dir : "", i);
	clear_all();
	snprintf(path, sizeof path, "%s", p);
	is_dir = dirty = mark_on = 0;
	cx = cy = ax_ = ay_ = scroll_x = scroll_y = 0;
	msg(&c_dim, "new sheet %s", pretty_path());
	update_title();
}

static void
reload(void)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s", path);
	load(p);
	if(!*message) msg(&c_ok, "reloaded");
}

static void
select_all(void)
{
	ax_ = COLS - 1, ay_ = ROWS - 1, cx = cy = 0;
	scroll_x = scroll_y = 0;
}

/* ------------------------------------------------------------- text editing
 *
 * The text of the cursor cell while it is being edited, and the minibuffer, are both a Text:
 * the emacs keys for text (C-f, M-b, C-k, C-y ...) work on whichever of the two is active. */

typedef struct { char *s; size_t n, cap, caret, mark; int mark_on; } Text;

static Text ed;                /* the cell being edited, see begin_edit() */
static int editing;
static Text mb;                /* the minibuffer */

static void
t_reserve(Text *t, size_t n)
{
	if(n + 1 > t->cap) t->s = xrealloc(t->s, t->cap = n + 64);
}

static void
t_set(Text *t, const char *s)
{
	size_t n = strlen(s);
	t_reserve(t, n);
	memcpy(t->s, s, n + 1);
	t->n = t->caret = n;
	t->mark = 0, t->mark_on = 0;
}

static void
t_insert(Text *t, const char *s, size_t n)
{
	t_reserve(t, t->n + n);
	memmove(t->s + t->caret + n, t->s + t->caret, t->n - t->caret + 1);
	memcpy(t->s + t->caret, s, n);
	if(t->mark >= t->caret) t->mark += n;
	t->n += n, t->caret += n;
}

static void
t_delete(Text *t, size_t a, size_t b)
{
	if(a > b) { size_t x = a; a = b; b = x; }
	if(b > t->n) b = t->n;
	memmove(t->s + a, t->s + b, t->n - b + 1);
	t->n -= b - a;
	if(t->caret >= b) t->caret -= b - a; else if(t->caret > a) t->caret = a;
	if(t->mark >= b) t->mark -= b - a; else if(t->mark > a) t->mark = a;
}

static size_t
u_next(const Text *t, size_t i)
{
	if(i >= t->n) return t->n;
	for(i++; i < t->n && (t->s[i] & 0xc0) == 0x80; i++);
	return i;
}

static size_t
u_prev(const Text *t, size_t i)
{
	if(!i) return 0;
	for(i--; i && (t->s[i] & 0xc0) == 0x80; i--);
	return i;
}

static int
is_word(const Text *t, size_t i)
{
	unsigned char c = (unsigned char)t->s[i];
	return c >= 0x80 || isalnum(c);
}

static size_t
word_end(const Text *t, size_t i)
{
	while(i < t->n && !is_word(t, i)) i = u_next(t, i);
	while(i < t->n && is_word(t, i)) i = u_next(t, i);
	return i;
}

static size_t
word_start(const Text *t, size_t i)
{
	while(i && !is_word(t, u_prev(t, i))) i = u_prev(t, i);
	while(i && is_word(t, u_prev(t, i))) i = u_prev(t, i);
	return i;
}

static void mini_changed(void);

/* the text a text key works on, or NULL in the grid */
static Text *
text_target(void);

/* after a change of t: the cell takes the new text, the minibuffer recomputes its candidates */
static void
text_changed(Text *t)
{
	if(t == &ed) {
		set_cell(cx, cy, ed.s);
		update_title();
	} else
		mini_changed();
}

/* typing or a text key in the grid starts editing the cursor cell, with the caret at its end */
static void
begin_edit(void)
{
	if(editing) return;
	editing = 1;
	t_set(&ed, cells[cy][cx] ? cells[cy][cx] : "");
	undo_grp++;
	ax_ = cx, ay_ = cy;
	mark_on = 0;
}

/* --------------------------------------------------------------- clipboard */

static void
own_clip(void)
{
	XSetSelectionOwner(dpy, a_clipboard, win, CurrentTime);
}

static void
paste_text(const char *s, size_t len)
{
	int w, h, dropped;
	int x0 = SX, y0 = SY;
	/* clipboard data is tab separated (what other spreadsheets produce) */
	while(len && (s[len - 1] == '\n' || s[len - 1] == '\r')) len--;
	if(!len) { msg(&c_dim, "the clipboard is empty"); return; }
	dropped = read_grid(s, len, x0, y0, '\t', &w, &h);
	cx = x0, cy = y0;
	ax_ = x0 + w - 1 < COLS ? x0 + w - 1 : COLS - 1;
	ay_ = y0 + h - 1 < ROWS ? y0 + h - 1 : ROWS - 1;
	if(dropped) msg(&c_error, "%d fields did not fit and were dropped", dropped);
	update_title();
}

/* clipboard text into the text being edited: one line, tabs and line ends become spaces */
static void
paste_into_text(const char *s, size_t len)
{
	Text *t = text_target();
	char *one;
	if(!t) return;
	while(len && (s[len - 1] == '\n' || s[len - 1] == '\r')) len--;
	one = xmalloc(len + 1);
	for(size_t i = 0; i < len; i++) one[i] = s[i] == '\t' || s[i] == '\n' || s[i] == '\r' ? ' ' : s[i];
	if(t->mark_on) { t_delete(t, t->mark, t->caret); t->mark_on = 0; }
	t->mark = t->caret;
	t_insert(t, one, len);
	free(one);
	text_changed(t);
}

static void
copy(int values)
{
	int w, h, x1 = EX, y1 = EY;
	size_t len;
	FILE *f;
	free(clip);
	clip = NULL;
	used_bounds(&w, &h);
	if(x1 >= w) x1 = w - 1 < SX ? SX : w - 1;
	if(y1 >= h) y1 = h - 1 < SY ? SY : h - 1;
	f = open_memstream(&clip, &len);
	write_grid(f, SX, SY, x1, y1, '\t', values);
	fclose(f);
	own_clip();
	msg(&c_ok, "copied %dx%d cells%s", x1 - SX + 1, y1 - SY + 1, values ? " as values" : "");
}

/* text that was killed in a cell or the minibuffer goes to the clipboard as well */
static void
copy_text(const char *s, size_t n)
{
	free(clip);
	clip = xmalloc(n + 1);
	memcpy(clip, s, n);
	clip[n] = 0;
	own_clip();
}

static void
clear_selection(void)
{
	for(int y = SY; y <= EY; y++)
		for(int x = SX; x <= EX; x++)
			set_cell(x, y, NULL);
	update_title();
}

static void
request_paste(int into_text)
{
	if(XGetSelectionOwner(dpy, a_clipboard) == win && clip) {
		if(into_text) paste_into_text(clip, strlen(clip));
		else paste_text(clip, strlen(clip));
	} else {
		paste_into = into_text;
		XConvertSelection(dpy, a_clipboard, a_utf8, a_prop, win, CurrentTime);
	}
}

static void
on_selection_notify(XSelectionEvent *e)
{
	Atom type;
	int format;
	unsigned long n, after;
	unsigned char *data = NULL;
	if(e->property == None) { msg(&c_dim, "the clipboard is empty"); return; }
	if(XGetWindowProperty(dpy, win, e->property, 0, 0x1000000, True, AnyPropertyType,
		   &type, &format, &n, &after, &data) == Success && data) {
		if(type == XInternAtom(dpy, "INCR", False))
			msg(&c_error, "the clipboard is too large to paste");
		else if(format == 8 && paste_into)
			paste_into_text((char *)data, n);
		else if(format == 8)
			paste_text((char *)data, n);
		XFree(data);
	}
}

static void
on_selection_request(XSelectionRequestEvent *e)
{
	XSelectionEvent r = { .type = SelectionNotify, .requestor = e->requestor,
		.selection = e->selection, .target = e->target, .time = e->time, .property = None };
	Atom prop = e->property == None ? e->target : e->property;
	if(e->target == a_targets) {
		Atom t[] = { a_targets, a_utf8, XA_STRING, a_text };
		XChangeProperty(dpy, e->requestor, prop, XA_ATOM, 32, PropModeReplace, (unsigned char *)t, 4);
		r.property = prop;
	} else if(clip && (e->target == a_utf8 || e->target == XA_STRING || e->target == a_text)) {
		XChangeProperty(dpy, e->requestor, prop, e->target == a_text ? a_utf8 : e->target, 8,
			PropModeReplace, (unsigned char *)clip, (int)strlen(clip));
		r.property = prop;
	}
	XSendEvent(dpy, e->requestor, False, 0, (XEvent *)&r);
}

/* ------------------------------------------------------------------ layout */

/* the help pane on the right (F1), as pinsel's */
static double
help_w(void)
{
	return help_open ? round(fmin(fmax(char_w * 46, win_w * 0.3), win_w * 0.45)) : 0;
}

static double grid_w(void) { return win_w - help_w(); }

static int
visible_rows(void)
{
	return (int)((win_h - 2 * bar_h - row_h) / row_h) + 1;
}

static double
col_x(int c)
{
	double x = rowhdr_w;
	for(int i = scroll_x; i < c; i++) x += col_w[i];
	return x;
}

static double grid_y(void) { return bar_h + row_h; }

static void
ensure_visible(void)
{
	int full = (int)((win_h - 2 * bar_h - row_h) / row_h);
	if(full < 1) full = 1;
	if(cy < scroll_y) scroll_y = cy;
	if(cy >= scroll_y + full) scroll_y = cy - full + 1;
	if(cx < scroll_x) scroll_x = cx;
	while(scroll_x < cx && col_x(cx) + col_w[cx] > grid_w()) scroll_x++;
}

static void
scroll_by(int dx, int dy)
{
	scroll_y += dy;
	scroll_x += dx;
	if(scroll_y > ROWS - 1) scroll_y = ROWS - 1;
	if(scroll_y < 0) scroll_y = 0;
	if(scroll_x > COLS - 1) scroll_x = COLS - 1;
	if(scroll_x < 0) scroll_x = 0;
}

/* hit test: col -1 = row header, row -1 = column header, returns 0 outside grid */
static int
hit(double px, double py, int *c, int *r)
{
	double x;
	if(py < bar_h || py >= win_h - bar_h || px >= grid_w()) return 0;
	*r = py < grid_y() ? -1 : scroll_y + (int)((py - grid_y()) / row_h);
	if(*r >= ROWS) *r = ROWS - 1;
	if(px < rowhdr_w) { *c = -1; return 1; }
	for(*c = scroll_x, x = rowhdr_w; *c < COLS - 1 && x + col_w[*c] <= px; x += col_w[(*c)++]);
	return 1;
}

static int
border_at(double px, double py)
{
	if(py < bar_h || py >= grid_y() || px >= grid_w()) return -1;
	for(int c = scroll_x; c < COLS; c++) {
		double x = col_x(c) + col_w[c];
		if(x > grid_w() + pad) break;
		if(fabs(px - x) <= pad) return c;
	}
	return -1;
}

/* --------------------------------------------------------------- minibuffer
 *
 * A prompt in the bottom bar, nebu style, with emacs completion listed above it. */

enum { P_NONE, P_GOTO, P_OPEN, P_SAVE, P_CMD, P_DESCRIBE, P_ISEARCH };
static struct {
	int kind;                  /* P_NONE: closed */
	const char *label;
	int sel, top;              /* the chosen candidate (-1 none), the first one shown */
	int moved;                 /* C-n / C-p chose one: RET and TAB take it */
	int confirm;               /* RET was pressed once on a risky answer */
	int back;                  /* isearch backward */
	int ox, oy, oax, oay, osx, osy; /* isearch: where it started */
} mini;
static char last_search[256];

typedef struct { char name[NAME_MAX + 2]; char note[96]; int dir; } Cand;
#define MAX_CAND 512
#define SHOW_CAND 10
static Cand cand[MAX_CAND];
static int ncand;

static Text *
text_target(void)
{
	if(mini.kind) return &mb;
	if(editing) return &ed;
	return NULL;
}

/* ----------------------------------------------------------------- drawing */

static void
set_color(cairo_t *cr, const Color *c)
{
	cairo_set_source_rgba(cr, c->r, c->g, c->b, c->a);
}

static void
fill_rect(cairo_t *cr, double x, double y, double w, double h, const Color *c)
{
	set_color(cr, c);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
}

static double
text_width(const char *s)
{
	int w, h;
	pango_layout_set_attributes(layout, NULL);
	pango_layout_set_width(layout, -1);
	pango_layout_set_text(layout, s, -1);
	pango_layout_get_pixel_size(layout, &w, &h);
	return w;
}

/* x of the caret before byte idx of s; for right-to-left text such as Arabic the logical
 * end is on the left */
static double
caret_x(const char *s, size_t idx)
{
	PangoRectangle r;
	char *valid = g_utf8_validate(s, -1, NULL) ? NULL : g_utf8_make_valid(s, -1);
	const char *t = valid ? valid : s;
	if(idx > strlen(t)) idx = strlen(t);
	pango_layout_set_attributes(layout, NULL);
	pango_layout_set_width(layout, -1);
	pango_layout_set_text(layout, t, -1);
	pango_layout_get_cursor_pos(layout, (int)idx, &r, NULL);
	g_free(valid);
	return r.x / (double)PANGO_SCALE;
}

/* align: 0 left, 1 right, 2 center. text is clipped with an ellipsis */
static double
draw_text_attr(cairo_t *cr, const char *s, double x, double y, double w, int align, const Color *c, PangoAttrList *attrs)
{
	int tw, th;
	char *valid = NULL;
	if(!*s || w <= 0) return 0;
	if(!g_utf8_validate(s, -1, NULL)) s = valid = g_utf8_make_valid(s, -1);
	pango_layout_set_text(layout, s, -1);
	pango_layout_set_attributes(layout, attrs);
	pango_layout_set_width(layout, (int)(w * PANGO_SCALE));
	pango_layout_set_alignment(layout, align == 1 ? PANGO_ALIGN_RIGHT : align == 2 ? PANGO_ALIGN_CENTER : PANGO_ALIGN_LEFT);
	pango_layout_get_pixel_size(layout, &tw, &th);
	set_color(cr, c);
	cairo_move_to(cr, x, y + (row_h - th) / 2);
	pango_cairo_show_layout(cr, layout);
	pango_layout_set_attributes(layout, NULL);
	g_free(valid);
	return tw;
}

static double
draw_text(cairo_t *cr, const char *s, double x, double y, double w, int align, const Color *c)
{
	return draw_text_attr(cr, s, x, y, w, align, c, NULL);
}

/* a label in a box, the way pinsel and the other programs mark a mode or themselves */
static double
chip(cairo_t *cr, const char *s, double x, double y, double h, const Color *fg, const Color *bg)
{
	double w = text_width(s) + 2 * pad;
	fill_rect(cr, x, y, w, h, bg);
	draw_text(cr, s, x + pad, y + (h - row_h) / 2, w, 0, fg);
	return w;
}

/* a section heading: the label in c_dim and a c_grid rule to the right edge */
static void
heading(cairo_t *cr, const char *s, double x, double y, double w)
{
	double tw = draw_text(cr, s, x, y, w, 0, &c_dim);
	fill_rect(cr, x + tw + pad, round(y + row_h / 2), w - tw - pad, lw, &c_grid);
}

static void
outline(cairo_t *cr, double x, double y, double w, double h, double l, const Color *c, int dashed)
{
	double d = l * 3;
	set_color(cr, c);
	cairo_set_line_width(cr, l);
	cairo_set_dash(cr, &d, dashed, 0);
	cairo_rectangle(cr, x + l / 2, y + l / 2, w - l, h - l);
	cairo_stroke(cr);
	cairo_set_dash(cr, NULL, 0, 0);
}

/* screen rectangle of a cell range, clipped to the grid; returns 0 if hidden */
static int
range_box(int ax, int ay, int bx, int by, double *x, double *y, double *w, double *h)
{
	int rows = visible_rows();
	if(bx < scroll_x || by < scroll_y || ay >= scroll_y + rows) return 0;
	if(ax < scroll_x) ax = scroll_x;
	if(ay < scroll_y) ay = scroll_y;
	if(by >= scroll_y + rows) by = scroll_y + rows;
	*x = col_x(ax), *w = col_x(bx) + col_w[bx] - *x;
	*y = grid_y() + (ay - scroll_y) * row_h, *h = (by - ay + 1) * row_h;
	return *x < grid_w();
}

/* one line of editable text with its caret (and region), scrolled so that the caret stays
 * in [lx, lx + avail) */
static void
draw_edit_line(cairo_t *cr, const Text *t, const char *s, size_t caret, double lx, double y, double avail,
	const Color *c, int show_caret)
{
	double tw = text_width(s), cx_ = caret_x(s, caret), x;
	PangoAttrList *attrs = NULL;
	if(t && t->mark_on && t->mark != t->caret) {
		PangoAttribute *a = pango_attr_background_new((guint16)(c_region.r * 65535),
			(guint16)(c_region.g * 65535), (guint16)(c_region.b * 65535));
		a->start_index = (guint)(t->mark < t->caret ? t->mark : t->caret);
		a->end_index = (guint)(t->mark < t->caret ? t->caret : t->mark);
		attrs = pango_attr_list_new();
		pango_attr_list_insert(attrs, a);
	}
	cairo_save(cr);
	cairo_rectangle(cr, lx, y, avail, row_h);
	cairo_clip(cr);
	x = cx_ + lw * 3 > avail ? lx + avail - cx_ - lw * 3 : lx;
	if(x + cx_ < lx + lw * 3) x = lx + lw * 3 - cx_; /* caret on the left (rtl) */
	if(x > lx && tw <= avail) x = lx;
	draw_text_attr(cr, s, x, y, tw + 2, 0, c, attrs);
	if(show_caret)
		fill_rect(cr, x + cx_ + (caret == strlen(s) && cx_ >= tw ? lw : 0), y + (row_h - line_h) / 2, lw * 1.5, line_h, &c_accent);
	cairo_restore(cr);
	if(attrs) pango_attr_list_unref(attrs);
}

static void draw_help(cairo_t *cr);
static void draw_cands(cairo_t *cr);

static void
draw_grid(cairo_t *cr)
{
	char buf[128];
	int rows = visible_rows(), k = V_EMPTY;
	double x, y, w, h, gw = 1, gwd = grid_w();
	Rect ref;
	int has_ref = parse_formula(cells[cy][cx], &ref);

	cairo_save(cr);
	cairo_rectangle(cr, 0, bar_h, gwd, win_h - 2 * bar_h);
	cairo_clip(cr);
	/* --- cells */
	cairo_save(cr);
	cairo_rectangle(cr, 0, grid_y(), gwd, win_h - bar_h - grid_y());
	cairo_clip(cr);
	if(has_ref && range_box(ref.ax, ref.ay, ref.bx, ref.by, &x, &y, &w, &h))
		fill_rect(cr, x, y, w, h, &c_ref_fill);
	if(range_box(SX, SY, EX, EY, &x, &y, &w, &h))
		fill_rect(cr, x, y, w, h, &c_sel_fill);
	set_color(cr, &c_grid);
	for(int r = 0; r <= rows; r++)
		cairo_rectangle(cr, 0, grid_y() + r * row_h - gw, gwd, gw);
	for(int c = scroll_x; c < COLS && (x = col_x(c)) < gwd; c++)
		cairo_rectangle(cr, x + col_w[c] - gw, grid_y(), gw, win_h);
	cairo_fill(cr);
	for(int r = scroll_y; r < scroll_y + rows && r < ROWS; r++) {
		y = grid_y() + (r - scroll_y) * row_h;
		for(int c = scroll_x; c < COLS && (x = col_x(c)) < gwd; c++) {
			const char *raw = cells[r][c], *t;
			const Color *col = &c_text;
			int align = 0;
			Rect fr;
			if(!raw) continue;
			t = cell_text(c, r, &k);
			if(k == V_ERR) col = &c_error, align = 1;
			else if(parse_formula(raw, &fr)) col = &c_accent, align = k == V_NUM;
			else if(k == V_NUM) col = &c_fg, align = 1;
			else if(is_dir && c == 0 && raw[strlen(raw) - 1] == '/') col = &c_dir;
			draw_text(cr, t, x + pad, y, col_w[c] - 2 * pad, align, col);
		}
	}
	if(has_ref && range_box(ref.ax, ref.ay, ref.bx, ref.by, &x, &y, &w, &h))
		outline(cr, x, y, w, h, lw, &c_ref, 1);
	if(range_box(SX, SY, EX, EY, &x, &y, &w, &h))
		outline(cr, x, y, w, h, lw, &c_accent, 0);
	if(range_box(cx, cy, cx, cy, &x, &y, &w, &h))
		outline(cr, x, y, w, h, 2 * lw, editing ? &c_accent : &c_fg, 0);
	cairo_restore(cr);

	/* --- column header */
	y = bar_h;
	fill_rect(cr, 0, y, gwd, row_h, &c_hdr_bg);
	for(int c = scroll_x; c < COLS && (x = col_x(c)) < gwd; c++) {
		int sel = c >= SX && c <= EX;
		if(sel) fill_rect(cr, x, y, col_w[c], row_h, &c_hdr_sel);
		fill_rect(cr, x + col_w[c] - gw, y, gw, row_h, &c_grid);
		buf[0] = 'A' + c, buf[1] = 0;
		draw_text(cr, buf, x, y, col_w[c], 2, sel ? &c_accent : &c_dim);
	}
	/* --- row header */
	fill_rect(cr, 0, grid_y(), rowhdr_w, win_h - grid_y(), &c_hdr_bg);
	for(int r = scroll_y; r < scroll_y + rows && r < ROWS; r++) {
		int sel = r >= SY && r <= EY;
		y = grid_y() + (r - scroll_y) * row_h;
		if(sel) fill_rect(cr, 0, y, rowhdr_w, row_h, &c_hdr_sel);
		snprintf(buf, sizeof buf, "%d", r);
		draw_text(cr, buf, 0, y, rowhdr_w - pad, 1, sel ? &c_accent : &c_dim);
	}
	fill_rect(cr, 0, bar_h, rowhdr_w, row_h, &c_hdr_bg);
	cairo_restore(cr);
}

static void
draw_top(cairo_t *cr)
{
	char buf[128], right[128] = "";
	double x, y = (bar_h - row_h) / 2, rw = 0;
	int w, h;
	fill_rect(cr, 0, 0, win_w, bar_h, &c_bg);
	/* the app chip and the rule: the accent with the keyboard, white without, as fvwm's
	 * borders and emacs's mode-line-inactive */
	x = chip(cr, "nebu", 0, 0, bar_h - lw, focused ? &c_bg : &c_fg, focused ? &c_accent : &c_bg) + pad;
	if(SX == EX && SY == EY) fmt_ref(buf, sizeof buf, cx, cy);
	else fmt_rect(buf, sizeof buf, SX, SY, EX, EY);
	x += draw_text(cr, buf, x, y, rowhdr_w * 3, 0, &c_accent) + 3 * pad;

	/* right: the size and sum of a selection, else the used area */
	if(used_bounds(&w, &h) && (SX != EX || SY != EY)) {
		double sum = 0;
		int nums = 0, k;
		for(int r = SY; r <= EY && r < h; r++)
			for(int c = SX; c <= EX && c < w; c++)
				if(cells[r][c]) {
					Val v = eval_cell(c, r);
					if(v.t == V_NUM) sum += v.n, nums++;
				}
		(void)k;
		if(nums) snprintf(right, sizeof right, "%d × %d   sum %s", EX - SX + 1, EY - SY + 1, fmt_num(sum));
		else snprintf(right, sizeof right, "%d × %d", EX - SX + 1, EY - SY + 1);
	} else if(used_bounds(&w, &h)) {
		char r2[32];
		fmt_rect(r2, sizeof r2, 0, 0, w - 1, h - 1);
		snprintf(right, sizeof right, "%s used", r2);
	}
	if(*right) rw = draw_text(cr, right, win_w / 2.0, y, win_w / 2.0 - pad, 1, &c_dim) + 3 * pad;

	{ /* paths read left to right, even with arabic or hebrew names: the whole
	   * path is a left-to-right isolate (LRI..PDI) and a left-to-right mark
	   * after every '/' keeps the components in order */
		char p[PATH_MAX * 4 + 8], *o = p;
		o += sprintf(o, "\u2066");
		for(const char *q = pretty_path(); *q; q++) {
			*o++ = *q;
			if(*q == '/') o += sprintf(o, "\u200e");
		}
		sprintf(o, "\u2069");
		x += draw_text(cr, p, x, y, win_w - x - rw - 4 * pad, 0, is_dir ? &c_dir : &c_fg);
	}
	if(dirty) draw_text(cr, "*", x + pad, y, 4 * pad, 0, &c_warn);
	fill_rect(cr, 0, bar_h - lw, win_w, lw, focused ? &c_accent : &c_fg);
}

static const char *
mini_hint(void)
{
	switch(mini.kind) {
	case P_GOTO: return "B500, C10:D20, 4000 or F   C-g quits";
	case P_OPEN: case P_SAVE: return "TAB completes   C-n C-p choose   ~ is home   C-g quits";
	case P_CMD: return "TAB completes   C-n C-p choose   RET runs   C-g quits";
	case P_DESCRIBE: return "TAB completes   RET describes   C-g quits";
	case P_ISEARCH: return "C-s next   C-r previous   RET stays   C-g returns";
	}
	return "";
}

static void
draw_bottom(cairo_t *cr)
{
	char buf[160];
	double y0 = win_h - bar_h, y = y0 + (bar_h - row_h) / 2, rw = 0, lx = pad, avail;
	int k = V_EMPTY;
	fill_rect(cr, 0, y0, win_w, bar_h, &c_bg);
	fill_rect(cr, 0, y0, win_w, lw, &c_grid);

	/* right: a pending prefix, a message, the prompt's hints or the result of a formula */
	if(*pending || describing) {
		snprintf(buf, sizeof buf, "%s%s%s", describing ? "describe key: " : "", pending, *pending ? "-" : "");
		rw = draw_text(cr, buf, win_w / 2.0, y, win_w / 2.0 - pad, 1, &c_accent) + 3 * pad;
	} else if(*message)
		rw = draw_text(cr, message, win_w * 0.25, y, win_w * 0.75 - pad, 1, message_color) + 3 * pad;
	else if(mini.kind)
		rw = draw_text(cr, mini_hint(), win_w / 2.0, y, win_w / 2.0 - pad, 1, &c_dim) + 3 * pad;
	avail = win_w - 2 * pad - rw;

	if(mini.kind) {
		double w = chip(cr, mini.label, 0, y0 + lw, bar_h - lw, &c_accent, &c_hdr_sel) + pad;
		draw_edit_line(cr, &mb, mb.s ? mb.s : "", mb.caret, w, y, win_w - w - rw - pad, &c_fg, 1);
		return;
	}
	{
		Rect ref;
		const char *raw = editing ? ed.s : cells[cy][cx] ? cells[cy][cx] : "";
		int has_ref = parse_formula(raw, &ref);
		const char *res = has_ref && !rw ? cell_text(cx, cy, &k) : NULL;
		if(res) {
			snprintf(buf, sizeof buf, "= \u2068%s\u2069", res); /* isolate rtl results */
			rw = draw_text(cr, buf, win_w / 2.0, y, win_w / 2.0 - pad, 1, k == V_ERR ? &c_error : &c_accent) + 3 * pad;
			avail = win_w - 2 * pad - rw;
		}
		draw_edit_line(cr, editing ? &ed : NULL, raw, editing ? ed.caret : strlen(raw), lx, y, avail,
			has_ref ? &c_accent : &c_fg, 1);
	}
}

static void
draw(void)
{
	cairo_t *cr = cairo_create(surface);
	if(*message && now() - message_time >= 8) message[0] = 0;
	pango_cairo_update_context(cr, pctx);
	pango_layout_context_changed(layout);
	cairo_push_group(cr);
	fill_rect(cr, 0, 0, win_w, win_h, &c_bg);
	draw_grid(cr);
	draw_help(cr);
	draw_top(cr);
	draw_cands(cr);
	draw_bottom(cr);
	cairo_pop_group_to_source(cr);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_flush(surface);
	XFlush(dpy);
}

/* ------------------------------------------------------------------ editing */

static void
move(int dx, int dy, int extend)
{
	editing = 0;
	cx += dx, cy += dy;
	if(cx < 0) cx = 0;
	if(cy < 0) cy = 0;
	if(cx >= COLS) cx = COLS - 1;
	if(cy >= ROWS) cy = ROWS - 1;
	if(!extend) ax_ = cx, ay_ = cy;
	ensure_visible();
}

static void
set_cursor(int x, int y, int extend)
{
	move(x - cx, y - cy, extend);
}

/* write the reference of range into cell (x,y) */
static void
write_ref(int x, int y, int ax, int ay, int bx, int by)
{
	char buf[32];
	if(x >= ax && x <= bx && y >= ay && y <= by) {
		msg(&c_error, "a cell cannot reference itself");
		return;
	}
	fmt_rect(buf, sizeof buf, ax, ay, bx, by);
	set_cell(x, y, buf);
	set_cursor(x, y, 0);
	update_title();
}

/* S-RET: the cursor cell receives a reference to the rest of the selection */
static void
inject(void)
{
	int ax = SX, ay = SY, bx = EX, by = EY;
	if(ax == bx && ay == by) { msg(&c_dim, "select a range first: the cursor cell gets a formula for the rest"); return; }
	if(ay != by) {
		if(cy == by) by--;
		else if(cy == ay) ay++;
		else { msg(&c_error, "the cursor must be on the edge of the selection"); return; }
	} else {
		if(cx == bx) bx--;
		else if(cx == ax) ax++;
	}
	mark_on = 0;
	write_ref(cx, cy, ax, ay, bx, by);
}

/* jump to the edge of the current block of data */
static void
jump(int dx, int dy, int extend)
{
	int x = cx, y = cy;
#define INSIDE(x, y) ((x) >= 0 && (y) >= 0 && (x) < COLS && (y) < ROWS)
	if(!INSIDE(x + dx, y + dy)) return;
	if(cells[y][x] && cells[y + dy][x + dx])
		while(INSIDE(x + dx, y + dy) && cells[y + dy][x + dx]) x += dx, y += dy;
	else
		for(x += dx, y += dy; !cells[y][x] && INSIDE(x + dx, y + dy); x += dx, y += dy);
#undef INSIDE
	move(x - cx, y - cy, extend);
}

static int
go_to(const char *s)
{
	int x0 = cx, y0 = cy, x1, y1;
	char *end;
	long row;
	while(*s == ' ') s++;
	if(isdigit((unsigned char)*s)) { /* row only */
		row = strtol(s, &end, 10);
		if(*end || row >= ROWS) return 0;
		y0 = (int)row;
	} else if(isalpha((unsigned char)*s) && !s[1]) { /* column only */
		if((x0 = toupper((unsigned char)*s) - 'A') >= COLS) return 0;
	} else if(!parse_ref(&s, &x0, &y0))
		return 0;
	x1 = x0, y1 = y0;
	if(*s == ':' && !(s++, parse_ref(&s, &x1, &y1))) return 0;
	while(*s == ' ') s++;
	if(*s) return 0;
	cx = x1, cy = y1;
	ensure_visible();
	set_cursor(x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1, 0);
	ax_ = x0 < x1 ? x1 : x0, ay_ = y0 < y1 ? y1 : y0;
	return 1;
}

static void
undo_redo(int redo)
{
	Log *from = redo ? &redo_log : &undo_log, *to = redo ? &undo_log : &redo_log;
	unsigned g;
	int n = 0;
	editing = 0;
	if(!from->n) { msg(&c_dim, redo ? "no further redo information" : "no further undo information"); return; }
	g = from->v[from->n - 1].grp;
	undo_into = to;
	while(from->n && from->v[from->n - 1].grp == g) {
		Change c = from->v[--from->n];
		set_cell(c.x, c.y, c.old);  /* logs the inverse into `to` */
		if(!n++) cx = ax_ = c.x, cy = ay_ = c.y;
		free(c.old);
	}
	undo_into = &undo_log;
	ensure_visible();
	update_title();
	msg(&c_dim, "%s (%d cell%s)", redo ? "redo" : "undo", n, n == 1 ? "" : "s");
}

/* incremental search over what the cells hold and show, in reading order */
static int
isearch_from(int start, int dir, int skip)
{
	int w, h, total, i;
	const char *q = mb.s && *mb.s ? mb.s : last_search;
	if(!*q || !used_bounds(&w, &h)) return 0;
	total = h * COLS;
	if(start >= total) start = total - 1;
	for(int n = 0; n < total; n++) {
		int k;
		i = ((start + dir * (n + skip)) % total + total) % total;
		const char *raw = cells[i / COLS][i % COLS];
		if(!raw) continue;
		if(strcasestr(raw, q) || strcasestr(cell_text(i % COLS, i / COLS, &k), q)) {
			cx = ax_ = i % COLS, cy = ay_ = i / COLS;
			ensure_visible();
			return 1;
		}
	}
	return 0;
}

static void
isearch_update(int skip)
{
	const char *q = mb.s && *mb.s ? mb.s : skip ? last_search : "";
	if(!*q) return;
	if(isearch_from(skip ? cy * COLS + cx : mini.oy * COLS + mini.ox, mini.back ? -1 : 1, skip))
		message[0] = 0;
	else
		msg(&c_error, "failing isearch: %s", q);
}

/* ---------------------------------------------------------------- commands
 *
 * The keys are emacs's (INTERFACE.md): a table of key sequences that name commands, and a
 * table of the commands with their documentation. M-x runs any command by its name, C-h k
 * and C-h f describe them, F1 lists them. A text key (CF_TEXT) works on the minibuffer when
 * it is open, else on the cell being edited, else on the grid. */

#define CF_TEXT 1              /* works on text: does not end the editing of a cell */
#define CF_MINI 2              /* also in the minibuffer */
#define CF_KEEP 4              /* leaves the editing of a cell alone */

enum { G_MOVE, G_SEL, G_EDIT, G_FILE, G_HELP, G_LAST };
static const char *group_name[G_LAST] = { "moving", "selection and clipboard", "changing cells", "files", "help and view" };

typedef struct {
	const char *name;
	void (*fn)(int);
	int arg, flags, group;
	const char *doc;
} Cmd;
typedef struct { const char *keys, *cmd; } Bind;

static int ext(void) { return shift_sel || mark_on; }

static int
last_used_col(int r)
{
	for(int c = COLS - 1; c >= 0; c--)
		if(cells[r][c]) return c;
	return 0;
}

static void mini_open(int kind, const char *label, const char *init);
static void mini_close(void);
static void mini_accept(void);
static void mini_complete(void);
static void cand_move(int d);
static void setup_font(void);

static void
c_char(int a)
{
	Text *t = text_target();
	if(t) { t->caret = a > 0 ? u_next(t, t->caret) : u_prev(t, t->caret); return; }
	move(a, 0, ext());
}

static void
c_cell(int a)
{
	if(mini.kind) { c_char(a); return; }
	move(a, 0, ext());
}

static void
c_line(int a)
{
	if(mini.kind) { cand_move(a); return; }
	move(0, a, ext());
}

static void
c_eol(int a)
{
	Text *t = text_target();
	if(t) { t->caret = a ? t->n : 0; return; }
	move(a ? last_used_col(cy) - cx : -cx, 0, ext());
}

static void
c_row_edge(int a)
{
	if(mini.kind) { mb.caret = a ? mb.n : 0; return; }
	move(a ? COLS - 1 - cx : -cx, 0, ext());
}

static void
c_word(int a)
{
	Text *t = text_target();
	if(t) { t->caret = a > 0 ? word_end(t, t->caret) : word_start(t, t->caret); return; }
	jump(a, 0, ext());
}

static void c_para(int a) { jump(0, a, ext()); }

static void
c_jump(int a)
{
	static const int d[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
	jump(d[a][0], d[a][1], ext());
}

static void
c_buf_edge(int a)
{
	int w, h;
	if(!a) { set_cursor(0, 0, ext()); return; }
	used_bounds(&w, &h);
	set_cursor(w ? w - 1 : 0, h ? h - 1 : 0, ext());
}

static void
c_page(int a)
{
	if(help_open) { help_scroll += a * (visible_rows() - 2); return; }
	move(0, a * (visible_rows() - 1), ext());
	scroll_by(0, a * (visible_rows() - 1));
	ensure_visible();
}

static void
c_recenter(int a)
{
	(void)a;
	scroll_y = cy - visible_rows() / 2;
	scroll_by(0, 0);
}

static void
c_set_mark(int a)
{
	Text *t = text_target();
	(void)a;
	if(t) { t->mark = t->caret, t->mark_on = 1; msg(&c_dim, "mark set"); return; }
	mark_on = 1;
	ax_ = cx, ay_ = cy;
	msg(&c_dim, "mark set - move to select, C-w cuts, M-w copies, C-g leaves");
}

static void
c_mark_whole(int a)
{
	Text *t = text_target();
	(void)a;
	if(t) { t->mark = 0, t->caret = t->n, t->mark_on = 1; return; }
	select_all();
	mark_on = 0;
}

static void
c_kill_region(int kill)
{
	Text *t = text_target();
	if(t) {
		size_t a, b;
		if(!t->mark_on) { msg(&c_dim, "the mark is not set - C-SPC sets it"); return; }
		a = t->mark < t->caret ? t->mark : t->caret, b = t->mark < t->caret ? t->caret : t->mark;
		copy_text(t->s + a, b - a);
		if(kill) t_delete(t, a, b);
		t->mark_on = 0;
		if(kill) text_changed(t);
		return;
	}
	copy(0);
	if(kill) clear_selection();
	mark_on = 0;
}

static void
c_copy_values(int a)
{
	(void)a;
	copy(1);
	mark_on = 0;
}

static void
c_yank(int a)
{
	(void)a;
	request_paste(text_target() != NULL);
}

static void
c_kill_line(int a)
{
	Text *t = text_target();
	(void)a;
	if(t) {
		copy_text(t->s + t->caret, t->n - t->caret);
		t_delete(t, t->caret, t->n);
		text_changed(t);
		return;
	}
	/* the rest of the row, from the cursor to Z, is cut */
	ax_ = COLS - 1, ay_ = cy;
	copy(0);
	clear_selection();
	ax_ = cx;
	mark_on = 0;
}

static void
c_delete(int a)
{
	Text *t = text_target();
	if(!t && a > 0) { clear_selection(); mark_on = 0; return; }
	if(!t) {
		if(SX != EX || SY != EY) { clear_selection(); mark_on = 0; return; }
		begin_edit();
		t = &ed;
	}
	if(t->mark_on && t->mark != t->caret) t_delete(t, t->mark, t->caret);
	else if(a > 0) t_delete(t, t->caret, u_next(t, t->caret));
	else t_delete(t, u_prev(t, t->caret), t->caret);
	t->mark_on = 0;
	text_changed(t);
}

static void
c_kill_word(int a)
{
	Text *t = text_target();
	size_t o;
	if(!t) { begin_edit(); t = &ed; }
	o = a > 0 ? word_end(t, t->caret) : word_start(t, t->caret);
	if(o == t->caret) return;
	copy_text(t->s + (o < t->caret ? o : t->caret), o < t->caret ? t->caret - o : o - t->caret);
	t_delete(t, t->caret, o);
	text_changed(t);
}

static void
c_transpose(int a)
{
	Text *t = text_target();
	size_t p, q, e;
	char tmp[8];
	(void)a;
	if(!t) { begin_edit(); t = &ed; }
	if(t->n < 2 || !t->caret) return;
	if(t->caret == t->n) t->caret = u_prev(t, t->caret);
	p = u_prev(t, t->caret), q = t->caret, e = u_next(t, q);
	if(q - p > sizeof tmp) return;
	memcpy(tmp, t->s + p, q - p);
	memmove(t->s + p, t->s + q, e - q);
	memcpy(t->s + p + (e - q), tmp, q - p);
	t->caret = e;
	text_changed(t);
}

static void
c_keyboard_quit(int a)
{
	(void)a;
	if(mini.kind) {
		if(mini.kind == P_ISEARCH) {
			cx = mini.ox, cy = mini.oy, ax_ = mini.oax, ay_ = mini.oay;
			scroll_x = mini.osx, scroll_y = mini.osy;
		}
		mini_close();
	} else if(editing) {
		if(ed.mark_on) ed.mark_on = 0;
		else editing = 0;
	} else if(mark_on || SX != EX || SY != EY)
		mark_on = 0, ax_ = cx, ay_ = cy;
	else if(help_open)
		help_open = 0;
	msg(&c_dim, "quit");
}

static void c_undo(int redo) { undo_redo(redo); }

static void
c_isearch(int back)
{
	if(mini.kind == P_ISEARCH) {
		mini.back = back;
		mini.label = back ? "isearch backward" : "isearch";
		if(!mb.n && *last_search) { t_set(&mb, last_search); isearch_update(0); return; }
		isearch_update(1);
		return;
	}
	mini_open(P_ISEARCH, back ? "isearch backward" : "isearch", "");
	mini.back = back;
}

static void c_mx(int a) { (void)a; mini_open(P_CMD, "M-x", ""); }
static void c_describe_function(int a) { (void)a; mini_open(P_DESCRIBE, "describe function", ""); }

static void
c_describe_key(int a)
{
	(void)a;
	describing = 1;
}

static void
c_help(int a)
{
	(void)a;
	help_open = !help_open;
	help_scroll = 0;
	ensure_visible();
}

static void
c_find_file(int a)
{
	char dir[PATH_MAX], init[PATH_MAX + 2];
	(void)a;
	base_dir(dir);
	snprintf(init, sizeof init, "%s%s", tilde(dir), strcmp(dir, "/") ? "/" : "");
	mini_open(P_OPEN, "find file", init);
}

static void
c_write_file(int a)
{
	(void)a;
	if(!is_dir) { mini_open(P_SAVE, "write file", pretty_path()); return; }
	{
		char init[PATH_MAX + 2];
		snprintf(init, sizeof init, "%s/", pretty_path());
		mini_open(P_SAVE, "write file", init);
	}
}

static void c_save(int a) { (void)a; save(); }
static void c_quit(int a) { (void)a; if(guard('q')) running = 0; }
static void c_revert(int a) { (void)a; if(guard('r')) reload(); }
static void c_new(int a) { (void)a; if(guard('n')) new_sheet(); }
static void c_open_target(int a) { open_cursor(a); }
static void c_parent(int a) { (void)a; open_parent(); }
static void c_inject(int a) { (void)a; inject(); }
static void c_goto(int a) { (void)a; mini_open(P_GOTO, "go to", ""); }

static void
c_newline(int a)
{
	(void)a;
	if(mini.kind) { mini_accept(); return; }
	mark_on = 0;
	move(0, 1, 0);
}

static void
c_tab(int a)
{
	if(mini.kind) { if(a > 0) mini_complete(); return; }
	mark_on = 0;
	move(a, 0, 0);
}

static void
c_scale(int a)
{
	ui_scale = a > 0 ? ui_scale * 1.1 : a < 0 ? ui_scale / 1.1 : 1;
	if(ui_scale < 0.5) ui_scale = 0.5;
	if(ui_scale > 4) ui_scale = 4;
	setup_font();
	ensure_visible();
	msg(&c_dim, "text scale %.0f%%", ui_scale * 100);
}

static const Cmd cmds[] = {
	{ "forward-char", c_char, 1, CF_TEXT | CF_MINI, G_MOVE, "move the caret right in text, else the cursor one cell right" },
	{ "backward-char", c_char, -1, CF_TEXT | CF_MINI, G_MOVE, "move the caret left in text, else the cursor one cell left" },
	{ "forward-cell", c_cell, 1, CF_MINI, G_MOVE, "move one cell right (S- extends the selection)" },
	{ "backward-cell", c_cell, -1, CF_MINI, G_MOVE, "move one cell left (S- extends the selection)" },
	{ "next-line", c_line, 1, CF_MINI, G_MOVE, "move one cell down; in the minibuffer, the next candidate" },
	{ "previous-line", c_line, -1, CF_MINI, G_MOVE, "move one cell up; in the minibuffer, the previous candidate" },
	{ "move-beginning-of-line", c_eol, 0, CF_TEXT | CF_MINI, G_MOVE, "the start of the text, else column A" },
	{ "move-end-of-line", c_eol, 1, CF_TEXT | CF_MINI, G_MOVE, "the end of the text, else the last filled cell of the row" },
	{ "beginning-of-row", c_row_edge, 0, CF_MINI, G_MOVE, "go to column A" },
	{ "end-of-row", c_row_edge, 1, CF_MINI, G_MOVE, "go to column Z" },
	{ "forward-word", c_word, 1, CF_TEXT | CF_MINI, G_MOVE, "a word right in text, else jump right to the edge of the data" },
	{ "backward-word", c_word, -1, CF_TEXT | CF_MINI, G_MOVE, "a word left in text, else jump left to the edge of the data" },
	{ "forward-paragraph", c_para, 1, 0, G_MOVE, "jump down to the edge of the data" },
	{ "backward-paragraph", c_para, -1, 0, G_MOVE, "jump up to the edge of the data" },
	{ "jump-right", c_jump, 0, 0, G_MOVE, "jump right to the edge of the data block" },
	{ "jump-left", c_jump, 1, 0, G_MOVE, "jump left to the edge of the data block" },
	{ "jump-down", c_jump, 2, 0, G_MOVE, "jump down to the edge of the data block" },
	{ "jump-up", c_jump, 3, 0, G_MOVE, "jump up to the edge of the data block" },
	{ "beginning-of-buffer", c_buf_edge, 0, 0, G_MOVE, "go to A0" },
	{ "end-of-buffer", c_buf_edge, 1, 0, G_MOVE, "go to the last used cell" },
	{ "scroll-up-command", c_page, 1, 0, G_MOVE, "a screen down (the help pane, when it is open)" },
	{ "scroll-down-command", c_page, -1, 0, G_MOVE, "a screen up (the help pane, when it is open)" },
	{ "recenter", c_recenter, 0, CF_KEEP, G_MOVE, "scroll so that the cursor is in the middle" },
	{ "goto-cell", c_goto, 0, 0, G_MOVE, "go to a cell (B500), a range (C10:D20), a row (4000) or a column (F)" },
	{ "isearch-forward", c_isearch, 0, CF_MINI, G_MOVE, "search the cells as you type; again: the next match" },
	{ "isearch-backward", c_isearch, 1, CF_MINI, G_MOVE, "search the cells backwards as you type" },

	{ "set-mark-command", c_set_mark, 0, CF_TEXT | CF_MINI, G_SEL, "set the mark: motion then extends the selection (or the region in text)" },
	{ "mark-whole-buffer", c_mark_whole, 0, CF_TEXT | CF_MINI, G_SEL, "select the whole sheet (the whole text, in text)" },
	{ "kill-region", c_kill_region, 1, CF_TEXT | CF_MINI, G_SEL, "cut the selection (the region, in text) to the clipboard" },
	{ "kill-ring-save", c_kill_region, 0, CF_TEXT | CF_MINI, G_SEL, "copy the selection (the region, in text) to the clipboard, tab separated" },
	{ "copy-values", c_copy_values, 0, 0, G_SEL, "copy the evaluated values of the selection instead of its formulas" },
	{ "yank", c_yank, 0, CF_TEXT | CF_MINI, G_SEL, "paste the clipboard at the top-left of the selection (into text, as text)" },
	{ "keyboard-quit", c_keyboard_quit, 0, CF_MINI | CF_KEEP, G_SEL, "leave a prefix, the minibuffer, the cell, the mark or the selection" },

	{ "delete-char", c_delete, 1, CF_TEXT | CF_MINI, G_EDIT, "delete the character after the caret, else clear the selected cells" },
	{ "delete-backward-char", c_delete, -1, CF_TEXT | CF_MINI, G_EDIT, "delete the character before the caret (clears a selection of several cells)" },
	{ "kill-word", c_kill_word, 1, CF_TEXT | CF_MINI, G_EDIT, "kill the word after the caret" },
	{ "backward-kill-word", c_kill_word, -1, CF_TEXT | CF_MINI, G_EDIT, "kill the word before the caret" },
	{ "kill-line", c_kill_line, 0, CF_TEXT | CF_MINI, G_EDIT, "kill to the end of the text; in the grid, cut the row from the cursor to Z" },
	{ "transpose-chars", c_transpose, 0, CF_TEXT | CF_MINI, G_EDIT, "swap the two characters at the caret" },
	{ "newline", c_newline, 0, CF_MINI, G_EDIT, "finish the cell and move down; in the minibuffer, accept" },
	{ "next-cell", c_tab, 1, CF_MINI, G_EDIT, "finish the cell and move right; in the minibuffer, complete" },
	{ "previous-cell", c_tab, -1, CF_MINI, G_EDIT, "finish the cell and move left" },
	{ "inject-reference", c_inject, 0, 0, G_EDIT, "write a formula for the rest of the selection into the cursor cell" },
	{ "undo", c_undo, 0, 0, G_EDIT, "undo the last change" },
	{ "redo", c_undo, 1, 0, G_EDIT, "redo what undo undid" },

	{ "find-file", c_find_file, 0, 0, G_FILE, "open a file or a directory (TAB completes)" },
	{ "save-buffer", c_save, 0, 0, G_FILE, "save the sheet (written atomically)" },
	{ "write-file", c_write_file, 0, 0, G_FILE, "save the sheet under another name and keep working on that" },
	{ "revert-buffer", c_revert, 0, 0, G_FILE, "read the file again, throwing away the changes" },
	{ "new-sheet", c_new, 0, 0, G_FILE, "an empty sheet in the directory of this one (untitled.csv)" },
	{ "open-cell-target", c_open_target, 0, 0, G_FILE, "open the file or directory named by the value of the cursor cell" },
	{ "insert-file", c_open_target, 1, 0, G_FILE, "insert the file named by the cursor cell into the sheet at the cursor" },
	{ "parent-directory", c_parent, 0, 0, G_FILE, "list the directory of this file, or the parent of a listing" },
	{ "quit", c_quit, 0, 0, G_FILE, "quit nebu (twice with unsaved changes)" },

	{ "help", c_help, 0, CF_KEEP, G_HELP, "show or hide the keys" },
	{ "describe-key", c_describe_key, 0, CF_KEEP, G_HELP, "say what the next key does" },
	{ "describe-function", c_describe_function, 0, CF_KEEP, G_HELP, "say what a command does and its keys" },
	{ "execute-extended-command", c_mx, 0, CF_KEEP, G_HELP, "run any command by its name" },
	{ "text-scale-increase", c_scale, 1, CF_KEEP, G_HELP, "a larger interface" },
	{ "text-scale-decrease", c_scale, -1, CF_KEEP, G_HELP, "a smaller interface" },
	{ "text-scale-reset", c_scale, 0, CF_KEEP, G_HELP, "the interface at the size of Xft.dpi" },
};

static const Bind keys[] = {
	{ "C-f", "forward-char" }, { "C-b", "backward-char" },
	{ "<right>", "forward-cell" }, { "<left>", "backward-cell" },
	{ "C-n", "next-line" }, { "<down>", "next-line" }, { "C-p", "previous-line" }, { "<up>", "previous-line" },
	{ "C-a", "move-beginning-of-line" }, { "C-e", "move-end-of-line" },
	{ "<home>", "beginning-of-row" }, { "<end>", "end-of-row" },
	{ "M-f", "forward-word" }, { "M-b", "backward-word" },
	{ "M-}", "forward-paragraph" }, { "M-{", "backward-paragraph" },
	{ "C-<right>", "jump-right" }, { "C-<left>", "jump-left" }, { "C-<down>", "jump-down" }, { "C-<up>", "jump-up" },
	{ "M-<", "beginning-of-buffer" }, { "C-<home>", "beginning-of-buffer" },
	{ "M->", "end-of-buffer" }, { "C-<end>", "end-of-buffer" },
	{ "C-v", "scroll-up-command" }, { "<next>", "scroll-up-command" },
	{ "M-v", "scroll-down-command" }, { "<prior>", "scroll-down-command" },
	{ "C-l", "recenter" },
	{ "M-g g", "goto-cell" }, { "M-g M-g", "goto-cell" },
	{ "C-s", "isearch-forward" }, { "C-r", "isearch-backward" },

	{ "C-SPC", "set-mark-command" }, { "C-@", "set-mark-command" }, { "C-x h", "mark-whole-buffer" },
	{ "C-w", "kill-region" }, { "M-w", "kill-ring-save" }, { "C-c w", "copy-values" }, { "C-y", "yank" },
	{ "C-g", "keyboard-quit" }, { "ESC", "keyboard-quit" },

	{ "C-d", "delete-char" }, { "<delete>", "delete-char" }, { "DEL", "delete-backward-char" },
	{ "M-d", "kill-word" }, { "M-DEL", "backward-kill-word" }, { "C-k", "kill-line" }, { "C-t", "transpose-chars" },
	{ "RET", "newline" }, { "TAB", "next-cell" }, { "<backtab>", "previous-cell" },
	{ "S-RET", "inject-reference" }, { "C-c r", "inject-reference" },
	{ "C-/", "undo" }, { "C-_", "undo" }, { "C-x u", "undo" }, { "C-z", "undo" },
	{ "C-?", "redo" }, { "C-M-_", "redo" },

	{ "C-x C-f", "find-file" }, { "C-x C-s", "save-buffer" }, { "C-x C-w", "write-file" },
	{ "C-c g", "revert-buffer" }, { "<f5>", "revert-buffer" }, { "C-c n", "new-sheet" },
	{ "C-c o", "open-cell-target" }, { "C-RET", "open-cell-target" },
	{ "C-c i", "insert-file" }, { "C-S-RET", "insert-file" },
	{ "C-c u", "parent-directory" }, { "C-c ^", "parent-directory" },
	{ "C-x C-c", "quit" },

	{ "<f1>", "help" }, { "C-h b", "help" }, { "C-h ?", "help" },
	{ "C-h k", "describe-key" }, { "C-h f", "describe-function" }, { "M-x", "execute-extended-command" },
	{ "C-x C-=", "text-scale-increase" }, { "C-x C-+", "text-scale-increase" },
	{ "C-x C--", "text-scale-decrease" }, { "C-x C-0", "text-scale-reset" },
};

#define LEN(a) (sizeof(a) / sizeof *(a))

static const Cmd *
cmd_find(const char *name)
{
	for(size_t i = 0; i < LEN(cmds); i++)
		if(!strcmp(cmds[i].name, name)) return &cmds[i];
	return NULL;
}

static const Bind *
bind_find(const char *seq)
{
	for(size_t i = 0; i < LEN(keys); i++)
		if(!strcmp(keys[i].keys, seq)) return &keys[i];
	return NULL;
}

static int
bind_prefix(const char *seq)
{
	size_t n = strlen(seq);
	for(size_t i = 0; i < LEN(keys); i++)
		if(!strncmp(keys[i].keys, seq, n) && keys[i].keys[n] == ' ') return 1;
	return 0;
}

/* the keys of a command, as the help shows them: "C-x C-s, <f2>"; at most max of them */
static const char *
keys_of(const char *name, int max)
{
	static char buf[128];
	int n = 0;
	buf[0] = 0;
	for(size_t i = 0; i < LEN(keys) && n < max; i++)
		if(!strcmp(keys[i].cmd, name) && strlen(buf) + strlen(keys[i].keys) + 3 < sizeof buf) {
			if(n++) strcat(buf, ", ");
			strcat(buf, keys[i].keys);
		}
	return buf;
}

static void
run_cmd(const Cmd *c)
{
	if(mini.kind && !(c->flags & CF_MINI)) {
		if(mini.kind != P_ISEARCH) {
			msg(&c_dim, "%s is not for the minibuffer - C-g leaves it", c->name);
			return;
		}
		if(mb.n) snprintf(last_search, sizeof last_search, "%s", mb.s); /* a key ends the search */
		mini_close();
	}
	confirmed = confirm, confirm = 0;
	if(!(c->flags & (CF_TEXT | CF_KEEP))) editing = 0;
	if(!(editing && (c->flags & CF_TEXT))) undo_grp++;
	c->fn(c->arg);
}

/* --------------------------------------------------------------- minibuffer */

static void
mini_open(int kind, const char *label, const char *init)
{
	if(mini.kind) mini_close();
	editing = 0;
	mini.kind = kind, mini.label = label;
	mini.ox = mini.oax = cx, mini.oy = mini.oay = cy, mini.oax = ax_, mini.oay = ay_;
	mini.osx = scroll_x, mini.osy = scroll_y;
	t_set(&mb, init);
	mini_changed();
}

static void
mini_close(void)
{
	mini.kind = P_NONE;
	ncand = 0;
}

static void
expand(const char *in, char *out)
{
	if(in[0] == '~' && (in[1] == '/' || !in[1]) && getenv("HOME"))
		snprintf(out, PATH_MAX, "%s%s", getenv("HOME"), in + 1);
	else
		snprintf(out, PATH_MAX, "%s", in);
}

static const char *cand_query;

static int
cand_cmp(const void *a, const void *b)
{
	const Cand *x = a, *y = b;
	if(x->dir != y->dir) return y->dir - x->dir;
	if(cand_query && *cand_query) {
		int px = !strncmp(x->name, cand_query, strlen(cand_query)), py = !strncmp(y->name, cand_query, strlen(cand_query));
		if(px != py) return py - px;
	}
	return strcmp(x->name, y->name);
}

/* the directory and the start of the name typed in a path prompt */
static void
path_parts(char *dir, const char **base, char *ex)
{
	const char *slash;
	char rel[PATH_MAX * 2];
	expand(mb.s, ex);
	if(ex[0] != '/') { /* relative to the directory of the current file */
		char d[PATH_MAX];
		base_dir(d);
		snprintf(rel, sizeof rel, "%s/%s", d, ex);
		snprintf(ex, PATH_MAX, "%s", rel);
	}
	slash = strrchr(ex, '/');
	snprintf(dir, PATH_MAX, "%.*s", slash == ex ? 1 : (int)(slash - ex), ex);
	*base = slash + 1;
}

static void
cands_update(void)
{
	ncand = 0;
	mini.sel = -1, mini.top = 0, mini.moved = 0;
	cand_query = NULL;
	if(mini.kind == P_OPEN || mini.kind == P_SAVE) {
		char dir[PATH_MAX], ex[PATH_MAX], full[PATH_MAX * 2];
		const char *base;
		size_t blen;
		DIR *d;
		struct dirent *e;
		struct stat st;
		path_parts(dir, &base, ex);
		blen = strlen(base);
		if(!(d = opendir(dir))) return;
		while((e = readdir(d)) && ncand < MAX_CAND) {
			Cand *c = &cand[ncand];
			if(strncmp(e->d_name, base, blen) || !strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
			if(e->d_name[0] == '.' && base[0] != '.') continue;
			snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
			c->dir = !stat(full, &st) && S_ISDIR(st.st_mode);
			snprintf(c->name, sizeof c->name, "%s%s", e->d_name, c->dir ? "/" : "");
			if(c->dir) c->note[0] = 0;
			else snprintf(c->note, sizeof c->note, "%s", fmt_num((double)st.st_size));
			ncand++;
		}
		closedir(d);
	} else if(mini.kind == P_CMD || mini.kind == P_DESCRIBE) {
		for(size_t i = 0; i < LEN(cmds) && ncand < MAX_CAND; i++) {
			if(!strstr(cmds[i].name, mb.s)) continue;
			snprintf(cand[ncand].name, sizeof cand[ncand].name, "%s", cmds[i].name);
			snprintf(cand[ncand].note, sizeof cand[ncand].note, "%s", keys_of(cmds[i].name, 2));
			cand[ncand++].dir = 0;
		}
		cand_query = mb.s;
	}
	qsort(cand, (size_t)ncand, sizeof *cand, cand_cmp);
}

static void
mini_changed(void)
{
	mini.confirm = 0;
	cands_update();
	if(mini.kind == P_ISEARCH) isearch_update(0);
}

static void
cand_move(int d)
{
	if(!ncand) return;
	mini.sel = mini.sel < 0 ? (d > 0 ? 0 : ncand - 1) : (mini.sel + d + ncand) % ncand;
	mini.moved = 1;
	if(mini.sel < mini.top) mini.top = mini.sel;
	if(mini.sel >= mini.top + SHOW_CAND) mini.top = mini.sel - SHOW_CAND + 1;
}

/* a candidate into the minibuffer: a file name replaces what follows the last slash */
static void
take_cand(int i)
{
	char t[PATH_MAX * 2];
	if(mini.kind == P_OPEN || mini.kind == P_SAVE) {
		const char *slash = strrchr(mb.s, '/');
		snprintf(t, sizeof t, "%.*s%s", slash ? (int)(slash - mb.s + 1) : 0, mb.s, cand[i].name);
	} else
		snprintf(t, sizeof t, "%s", cand[i].name);
	t_set(&mb, t);
	mini_changed();
}

static void
mini_complete(void)
{
	size_t typed, lcp;
	const char *base;
	if(mini.moved && mini.sel >= 0) { take_cand(mini.sel); return; }
	if(mini.kind == P_OPEN || mini.kind == P_SAVE) {
		char dir[PATH_MAX], ex[PATH_MAX];
		path_parts(dir, &base, ex);
		typed = strlen(base);
	} else if(mini.kind == P_CMD || mini.kind == P_DESCRIBE) {
		int np = 0, first = -1;
		for(int i = 0; i < ncand; i++)
			if(!strncmp(cand[i].name, mb.s, mb.n)) { if(first < 0) first = i; np++; }
		if(ncand == 1) { take_cand(0); return; }
		if(!np) { msg(&c_dim, "%d commands contain %s - C-n C-p choose", ncand, mb.s); return; }
		/* the common prefix of the ones that start with the text */
		lcp = strlen(cand[first].name);
		for(int i = 0; i < ncand; i++) {
			size_t k = 0;
			if(strncmp(cand[i].name, mb.s, mb.n)) continue;
			while(k < lcp && cand[i].name[k] == cand[first].name[k]) k++;
			lcp = k;
		}
		if(lcp > mb.n) {
			char t[NAME_MAX + 2];
			snprintf(t, sizeof t, "%.*s", (int)lcp, cand[first].name);
			t_set(&mb, t);
			mini_changed();
		} else
			msg(&c_dim, "%d matches - C-n C-p choose", ncand);
		return;
	} else
		return;
	if(!ncand) { msg(&c_error, "no match"); return; }
	if(ncand == 1) { take_cand(0); return; }
	lcp = strlen(cand[0].name);
	for(int i = 1; i < ncand; i++) {
		size_t k = 0;
		while(k < lcp && cand[i].name[k] == cand[0].name[k]) k++;
		lcp = k;
	}
	if(lcp > typed) {
		char t[PATH_MAX * 2];
		snprintf(t, sizeof t, "%s%.*s", mb.s, (int)(lcp - typed), cand[0].name + typed);
		t_set(&mb, t);
		mini_changed();
	} else
		msg(&c_dim, "%d matches - C-n C-p choose", ncand);
}

static int
path_accept(void)
{
	char abs[PATH_MAX], old[PATH_MAX], ex[PATH_MAX];
	struct stat st;
	int old_dir = is_dir;
	if(!mb.n) return 1;
	expand(mb.s, ex);
	if(ex[0] != '/') { /* relative to the directory of the current file */
		char dir[PATH_MAX], rel[PATH_MAX * 2];
		base_dir(dir);
		snprintf(rel, sizeof rel, "%s/%s", dir, ex);
		snprintf(ex, sizeof ex, "%s", rel);
	}
	absolutize(ex, abs);
	if(mini.kind == P_OPEN) {
		if(dirty && !mini.confirm) {
			mini.confirm = 1;
			msg(&c_warn, "modified - RET again discards the changes");
			return 0;
		}
		load(abs);
		return 1;
	}
	/* write file */
	if(!stat(abs, &st) && S_ISDIR(st.st_mode)) { msg(&c_error, "that is a directory"); return 0; }
	if(!stat(abs, &st) && strcmp(abs, path) && !mini.confirm) {
		mini.confirm = 1;
		msg(&c_warn, "%s exists - RET again overwrites it", tilde(abs));
		return 0;
	}
	snprintf(old, sizeof old, "%s", path);
	snprintf(path, sizeof path, "%s", abs);
	is_dir = 0;
	if(save()) return 1;
	snprintf(path, sizeof path, "%s", old);
	is_dir = old_dir;
	return 0;
}

static void
mini_accept(void)
{
	switch(mini.kind) {
	case P_GOTO:
		if(go_to(mb.s)) mini_close();
		else msg(&c_error, "not a cell: %s", mb.s);
		return;
	case P_ISEARCH:
		if(mb.n) snprintf(last_search, sizeof last_search, "%s", mb.s);
		mini_close();
		return;
	case P_CMD: case P_DESCRIBE: {
		const Cmd *c = cmd_find(mini.moved && mini.sel >= 0 ? cand[mini.sel].name : mb.s);
		const int kind = mini.kind;
		char keys_buf[128];
		if(!c && ncand == 1) c = cmd_find(cand[0].name);
		if(!c) { msg(&c_error, "no command %s - TAB completes", mb.s); return; }
		mini_close();
		if(kind == P_DESCRIBE) {
			snprintf(keys_buf, sizeof keys_buf, "%s", keys_of(c->name, 4));
			msg(&c_accent, "%s (%s): %s", c->name, *keys_buf ? keys_buf : "M-x only", c->doc);
			return;
		}
		snprintf(this_keys, sizeof this_keys, "M-x %s", c->name);
		run_cmd(c);
		return;
	}
	case P_OPEN: case P_SAVE:
		if(mini.moved && mini.sel >= 0) {
			int dir = cand[mini.sel].dir;
			take_cand(mini.sel);
			if(dir) return;  /* into the directory: keep asking */
		}
		if(path_accept()) mini_close();
		return;
	}
}

/* ------------------------------------------------------- candidates, help */

static void
draw_cands(cairo_t *cr)
{
	int n = ncand - mini.top < SHOW_CAND ? ncand - mini.top : SHOW_CAND;
	double y0, y;
	if(!mini.kind || n <= 0) return;
	y0 = win_h - bar_h - n * row_h;
	fill_rect(cr, 0, y0 - lw, win_w, n * row_h + lw, &c_bg);
	fill_rect(cr, 0, y0 - lw, win_w, lw, &c_grid);
	for(int i = 0; i < n; i++) {
		const Cand *c = &cand[mini.top + i];
		const int sel = mini.top + i == mini.sel;
		double nw;
		y = y0 + i * row_h;
		if(sel) {
			fill_rect(cr, 0, y, win_w, row_h, &c_hdr_sel);
			fill_rect(cr, 0, y, 2 * lw, row_h, &c_accent);
		}
		nw = *c->note ? draw_text(cr, c->note, win_w / 2.0, y, win_w / 2.0 - pad, 1, &c_dim) + 3 * pad : 0;
		draw_text(cr, c->name, 2 * pad, y, win_w - 3 * pad - nw, 0, sel ? &c_accent : c->dir ? &c_dir : &c_fg);
	}
	if(ncand > n) {
		char buf[32];
		snprintf(buf, sizeof buf, "%d/%d", mini.sel >= 0 ? mini.sel + 1 : 0, ncand);
		draw_text(cr, buf, win_w / 2.0, y0 - lw - row_h, win_w / 2.0 - pad, 1, &c_dim);
	}
}

static void
draw_help(cairo_t *cr)
{
	double x0 = win_w - help_w(), w = help_w() - 2 * pad, y, top = bar_h, bot = win_h - bar_h;
	double kw = fmin(char_w * 17, w * 0.45);
	int line = 0, total = 0, page;
	if(!help_open) return;
	fill_rect(cr, x0, top, help_w(), bot - top, &c_bg);
	fill_rect(cr, x0, top, lw, bot - top, &c_grid);
	cairo_save(cr);
	cairo_rectangle(cr, x0, top, help_w(), bot - top);
	cairo_clip(cr);
	/* count the lines, so that the scroll stays inside them */
	total = 3;
	for(int g = 0; g < G_LAST; g++) {
		total += 2;
		for(size_t i = 0; i < LEN(cmds); i++) if(cmds[i].group == g) total++;
	}
	page = (int)((bot - top - pad) / row_h);
	if(help_scroll > total - page) help_scroll = total - page;
	if(help_scroll < 0) help_scroll = 0;
#define LINE() (y = top + pad / 2 + (line++ - help_scroll) * row_h)
	x0 += pad;
	LINE(); draw_text(cr, "help   F1 closes   C-h k a key", x0, y, w, 0, &c_dim);
	LINE(); draw_text(cr, "C-h f a command   M-x any command", x0, y, w, 0, &c_dim);
	LINE();
	for(int g = 0; g < G_LAST; g++) {
		LINE(); heading(cr, group_name[g], x0, y, w);
		for(size_t i = 0; i < LEN(cmds); i++) {
			const char *k;
			if(cmds[i].group != g) continue;
			k = keys_of(cmds[i].name, 2);
			LINE();
			if(y < top - row_h || y > bot) continue;
			draw_text(cr, *k ? k : "M-x", x0, y, kw - pad, 0, *k ? &c_accent : &c_dim);
			draw_text(cr, cmds[i].name, x0 + kw, y, w - kw, 0, &c_text);
		}
		LINE();
	}
#undef LINE
	cairo_restore(cr);
}

/* ------------------------------------------------------------------- keys */

/* a key in emacs's notation: C-x, M-<, S-<left>, C-M-v; 0 for a modifier alone */
static int
key_name(KeySym ks, unsigned state, char *out, size_t n)
{
	char base[32];
	int named = 1;
	switch(ks) {
	case XK_Return: case XK_KP_Enter: strcpy(base, "RET"); break;
	case XK_Tab: strcpy(base, "TAB"); break;
	case XK_ISO_Left_Tab: strcpy(base, "<backtab>"); state &= ~ShiftMask; break;
	case XK_BackSpace: strcpy(base, "DEL"); break;
	case XK_Delete: case XK_KP_Delete: strcpy(base, "<delete>"); break;
	case XK_Escape: strcpy(base, "ESC"); break;
	case XK_space: case XK_KP_Space: strcpy(base, "SPC"); break;
	case XK_Left: case XK_KP_Left: strcpy(base, "<left>"); break;
	case XK_Right: case XK_KP_Right: strcpy(base, "<right>"); break;
	case XK_Up: case XK_KP_Up: strcpy(base, "<up>"); break;
	case XK_Down: case XK_KP_Down: strcpy(base, "<down>"); break;
	case XK_Home: case XK_KP_Home: strcpy(base, "<home>"); break;
	case XK_End: case XK_KP_End: strcpy(base, "<end>"); break;
	case XK_Prior: case XK_KP_Prior: strcpy(base, "<prior>"); break;
	case XK_Next: case XK_KP_Next: strcpy(base, "<next>"); break;
	case XK_KP_Add: strcpy(base, "+"), named = 0; break;
	case XK_KP_Subtract: strcpy(base, "-"), named = 0; break;
	case XK_KP_Divide: strcpy(base, "/"), named = 0; break;
	default:
		if(ks >= XK_F1 && ks <= XK_F35) snprintf(base, sizeof base, "<f%d>", (int)(ks - XK_F1 + 1));
		else if((ks >= 0x21 && ks <= 0x7e) || (ks >= 0xa0 && ks <= 0xff) || (ks >= 0x1000100 && ks <= 0x110ffff)) {
			gunichar u = ks >= 0x1000000 ? (gunichar)(ks - 0x1000000) : (gunichar)ks;
			if((state & LockMask) && !(state & ShiftMask)) u = g_unichar_tolower(u);
			base[g_unichar_to_utf8(u, base)] = 0;
			named = 0;
		} else if(IsModifierKey(ks) || ks == XK_ISO_Level3_Shift || ks == XK_Mode_switch || !ks)
			return 0;
		else {
			const char *s = XKeysymToString(ks);
			snprintf(base, sizeof base, "<%s>", s ? s : "?");
		}
	}
	snprintf(out, n, "%s%s%s%s", state & ControlMask ? "C-" : "", state & Mod1Mask ? "M-" : "",
		named && (state & ShiftMask) ? "S-" : "", base);
	return 1;
}

/* typed text: into the minibuffer, else into the cursor cell */
static void
type_text(const char *s, int n)
{
	if(n <= 0 || (unsigned char)s[0] < 0x20 || s[0] == 0x7f) return;
	if(mini.kind) {
		if(mb.mark_on && mb.mark != mb.caret) t_delete(&mb, mb.mark, mb.caret);
		mb.mark_on = 0;
		t_insert(&mb, s, (size_t)n);
		text_changed(&mb);
		return;
	}
	confirmed = confirm = 0;
	begin_edit();
	if(ed.mark_on && ed.mark != ed.caret) t_delete(&ed, ed.mark, ed.caret);
	ed.mark_on = 0;
	t_insert(&ed, s, (size_t)n);
	text_changed(&ed);
}

static void
on_key(XKeyEvent *e)
{
	char buf[64], kn[48], seq[160];
	KeySym ks = NoSymbol;
	Status st;
	const Bind *b;
	unsigned state = e->state;
	int n;

	if(xic) n = Xutf8LookupString(xic, e, buf, sizeof buf - 1, &ks, &st);
	else n = XLookupString(e, buf, sizeof buf - 1, &ks, NULL);
	buf[n > 0 ? n : 0] = 0;
	/* Super is Meta, as in the user's emacs (x-super-keysym 'meta) */
	if(state & Mod4Mask) state = (state & ~Mod4Mask) | Mod1Mask;
	if(!key_name(ks, state, kn, sizeof kn)) {
		if(n > 0 && !IsModifierKey(ks) && ks != XK_ISO_Level3_Shift) type_text(buf, n); /* an input method's text */
		return;
	}
	message[0] = 0;
	shift_sel = 0;
	if(*pending && (!strcmp(kn, "C-g") || !strcmp(kn, "ESC"))) {
		msg(&c_dim, "%s - quit", pending);
		pending[0] = 0;
		describing = 0;
		return;
	}
	snprintf(seq, sizeof seq, "%s%s%s", pending, *pending ? " " : "", kn);
	b = bind_find(seq);
	if(!b) { /* S-<key> unbound: <key>, and the motion extends the selection (emacs's shift-select) */
		char *s = strstr(seq, "S-"), alt[160];
		if(s && (s == seq || s[-1] == ' ' || s[-1] == '-')) {
			snprintf(alt, sizeof alt, "%.*s%s", (int)(s - seq), seq, s + 2);
			if((b = bind_find(alt))) shift_sel = 1;
		}
	}
	if(b) {
		const Cmd *c = cmd_find(b->cmd);
		pending[0] = 0;
		if(describing) {
			describing = 0;
			if(c) msg(&c_accent, "%s runs %s: %s", seq, c->name, c->doc);
			return;
		}
		snprintf(this_keys, sizeof this_keys, "%s", seq);
		if(c) run_cmd(c);
		return;
	}
	if(bind_prefix(seq)) {
		snprintf(pending, sizeof pending, "%.60s", seq);
		return;
	}
	if(*pending || describing) {
		if(describing && !*pending && !(state & (ControlMask | Mod1Mask)))
			msg(&c_accent, "%s is not a command: it types itself into the cell", seq);
		else
			msg(&c_dim, "%s is undefined", seq);
		pending[0] = 0;
		describing = 0;
		return;
	}
	if(state & (ControlMask | Mod1Mask)) {
		msg(&c_dim, "%s is undefined - F1 lists the keys, M-x the commands", seq);
		return;
	}
	type_text(buf, n);
}

/* --------------------------------------------------------------- the icon */

/* a neon grid sheet, drawn as veda draws its icons: a 24 unit design, a wide translucent
 * halo, then the crisp core, tinted with the accent (INTERFACE.md) */
static void
icon_path(cairo_t *cr)
{
	/* a portrait sheet, 16 x 18, three columns and three rows */
	cairo_rectangle(cr, 4, 3, 16, 18);
	cairo_move_to(cr, 4 + 16 / 3.0, 3), cairo_line_to(cr, 4 + 16 / 3.0, 21);
	cairo_move_to(cr, 4 + 32 / 3.0, 3), cairo_line_to(cr, 4 + 32 / 3.0, 21);
	cairo_move_to(cr, 4, 9), cairo_line_to(cr, 20, 9);
	cairo_move_to(cr, 4, 15), cairo_line_to(cr, 20, 15);
}

static void
set_icon(void)
{
	static const int sizes[] = { 16, 32, 48, 64, 128 };
	size_t total = 0, o = 0;
	unsigned long *data;
	for(size_t i = 0; i < LEN(sizes); i++) total += 2 + (size_t)(sizes[i] * sizes[i]);
	data = xmalloc(total * sizeof *data);
	for(size_t i = 0; i < LEN(sizes); i++) {
		const int s = sizes[i];
		cairo_surface_t *img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, s, s);
		cairo_t *cr = cairo_create(img);
		unsigned char *px;
		int stride;
		cairo_scale(cr, s / 24.0, s / 24.0);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
		/* the halo as one group, so that where its strokes cross they do not add up */
		cairo_push_group(cr);
		icon_path(cr);
		set_color(cr, &c_accent);
		cairo_set_line_width(cr, 5.0);
		cairo_stroke(cr);
		cairo_pop_group_to_source(cr);
		cairo_paint_with_alpha(cr, 0.22);
		icon_path(cr);
		set_color(cr, &c_accent);
		cairo_set_line_width(cr, 1.8);
		cairo_stroke(cr);
		cairo_destroy(cr);
		cairo_surface_flush(img);
		px = cairo_image_surface_get_data(img);
		stride = cairo_image_surface_get_stride(img);
		data[o++] = (unsigned long)s, data[o++] = (unsigned long)s;
		for(int y = 0; y < s; y++)
			for(int x = 0; x < s; x++) {
				uint32_t p = *(uint32_t *)(px + y * stride + x * 4), a = p >> 24, r, g, bl;
				/* cairo is premultiplied, _NET_WM_ICON is not */
				r = a ? ((p >> 16 & 0xff) * 255 + a / 2) / a : 0;
				g = a ? ((p >> 8 & 0xff) * 255 + a / 2) / a : 0;
				bl = a ? ((p & 0xff) * 255 + a / 2) / a : 0;
				data[o++] = (unsigned long)a << 24 | (unsigned long)(r > 255 ? 255 : r) << 16 |
					(unsigned long)(g > 255 ? 255 : g) << 8 | (bl > 255 ? 255 : bl);
			}
		cairo_surface_destroy(img);
	}
	XChangeProperty(dpy, win, a_net_icon, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)data, (int)total);
	free(data);
}

/* --------------------------------------------------------------- x11 setup */

static void
setup_font(void)
{
	PangoFontDescription *fd = pango_font_description_from_string(font_name);
	PangoFontMetrics *m;
	PangoFontMap *fm = pango_cairo_font_map_get_default();
	if(layout) g_object_unref(layout);
	if(pctx) g_object_unref(pctx);
	pctx = pango_font_map_create_context(fm);
	pango_cairo_context_set_resolution(pctx, dpi * ui_scale);
	{
		cairo_font_options_t *fo = cairo_font_options_create();
		cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_GRAY);
		cairo_font_options_set_hint_style(fo, CAIRO_HINT_STYLE_SLIGHT);
		cairo_font_options_set_hint_metrics(fo, CAIRO_HINT_METRICS_ON);
		pango_cairo_context_set_font_options(pctx, fo);
		cairo_font_options_destroy(fo);
	}
	pango_context_set_font_description(pctx, fd);
	layout = pango_layout_new(pctx);
	pango_layout_set_font_description(layout, fd);
	pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
	pango_layout_set_single_paragraph_mode(layout, TRUE);
	m = pango_context_get_metrics(pctx, fd, NULL);
	line_h = ceil((pango_font_metrics_get_ascent(m) + pango_font_metrics_get_descent(m)) / (double)PANGO_SCALE);
	char_w = pango_font_metrics_get_approximate_digit_width(m) / (double)PANGO_SCALE;
	pango_font_metrics_unref(m);
	pango_font_description_free(fd);
	if(line_h < 1) line_h = 1; /* a broken font must not break the layout */
	if(char_w < 1) char_w = 1;

	pad = round(line_h / 4);
	row_h = line_h + pad;
	bar_h = row_h + pad;
	lw = fmax(1, round(dpi * ui_scale / 96));
	rowhdr_w = round(char_w * 4 + 2 * pad);
	for(int i = 0; i < COLS; i++) {  /* text scale keeps the widths a column was given */
		if(col_u[i] <= 0) col_u[i] = 12 + 2 * pad / char_w;
		col_w[i] = round(col_u[i] * char_w);
	}
}

static void
read_dpi(void)
{
	char *rms = XResourceManagerString(dpy), *type;
	XrmValue v;
	XrmDatabase db;
	if(!rms || !(db = XrmGetStringDatabase(rms))) return;
	if(XrmGetResource(db, "Xft.dpi", "Xft.Dpi", &type, &v) && v.addr && atof(v.addr) > 0)
		dpi = atof(v.addr);
	XrmDestroyDatabase(db);
}

static void
setup_x(void)
{
	XSetWindowAttributes wa = { .background_pixel = BlackPixel(dpy, DefaultScreen(dpy)),
		.bit_gravity = NorthWestGravity };
	XClassHint ch = { "nebu", "Nebu" };
	XIM xim;

	scr = DefaultScreen(dpy);
	XrmInitialize();
	read_dpi();
	setup_font();
	win_w = (int)(rowhdr_w + col_w[0] * 8 + 1);
	win_h = (int)(bar_h * 2 + row_h * 25);
	if(win_w > DisplayWidth(dpy, scr) * 9 / 10) win_w = DisplayWidth(dpy, scr) * 9 / 10;
	if(win_h > DisplayHeight(dpy, scr) * 9 / 10) win_h = DisplayHeight(dpy, scr) * 9 / 10;

	win = XCreateWindow(dpy, RootWindow(dpy, scr), 0, 0, win_w, win_h, 0, CopyFromParent,
		InputOutput, CopyFromParent, CWBackPixel | CWBitGravity, &wa);
	XSetClassHint(dpy, win, &ch);
	XSelectInput(dpy, win, ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
		PointerMotionMask | StructureNotifyMask | FocusChangeMask);

	a_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
	a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	a_targets = XInternAtom(dpy, "TARGETS", False);
	a_text = XInternAtom(dpy, "TEXT", False);
	a_prop = XInternAtom(dpy, "NEBU_CLIP", False);
	a_net_name = XInternAtom(dpy, "_NET_WM_NAME", False);
	a_net_icon = XInternAtom(dpy, "_NET_WM_ICON", False);
	a_wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	XSetWMProtocols(dpy, win, &a_wm_delete, 1);
	set_icon();

	if(XSetLocaleModifiers("") && (xim = XOpenIM(dpy, NULL, NULL, NULL)))
		xic = XCreateIC(xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
			XNClientWindow, win, XNFocusWindow, win, NULL);

	cur_arrow = XCreateFontCursor(dpy, XC_left_ptr);
	cur_resize = XCreateFontCursor(dpy, XC_sb_h_double_arrow);
	XDefineCursor(dpy, win, cur_arrow);

	surface = cairo_xlib_surface_create(dpy, win, DefaultVisual(dpy, scr), win_w, win_h);
	XMapWindow(dpy, win);
}

/* ------------------------------------------------------------------ events */

static void
on_button(XButtonEvent *e)
{
	int c, r, b;
	if((e->button == Button4 || e->button == Button5) && help_open && e->x >= grid_w()) {
		help_scroll += e->button == Button4 ? -3 : 3;
		return;
	}
	if(e->button == Button4 || e->button == Button5) {
		int d = e->button == Button4 ? -3 : 3;
		if(e->state & ShiftMask) scroll_by(d > 0 ? 1 : -1, 0);
		else scroll_by(0, d);
		return;
	}
	if(e->button == 6 || e->button == 7) { scroll_by(e->button == 6 ? -1 : 1, 0); return; }
	if(e->button == Button1 && (b = border_at(e->x, e->y)) >= 0) {
		resizing = b, resize_x0 = e->x, resize_w0 = col_w[b];
		return;
	}
	if(!hit(e->x, e->y, &c, &r)) return;
	message[0] = 0;
	editing = 0;
	mark_on = 0;
	if(e->button == Button3) {
		if(c >= 0 && r >= 0) { undo_grp++; write_ref(c, r, SX, SY, EX, EY); }
		return;
	}
	if(e->button != Button1) return;
	if(c < 0 && r < 0) { select_all(); return; }
	if(r < 0) { ax_ = c, ay_ = ROWS - 1, cx = c, cy = 0; dragging = 2; scroll_y = 0; return; }
	if(c < 0) { ax_ = COLS - 1, ay_ = r, cx = 0, cy = r; dragging = 3; scroll_x = 0; return; }
	cx = c, cy = r;
	if(!(e->state & ShiftMask)) ax_ = c, ay_ = r;
	dragging = 1;
}

static void
on_motion(XMotionEvent *e)
{
	int c, r;
	if(resizing >= 0) {
		col_w[resizing] = fmax(char_w * 2 + 2 * pad, resize_w0 + e->x - resize_x0);
		col_u[resizing] = col_w[resizing] / char_w;
		return;
	}
	XDefineCursor(dpy, win, border_at(e->x, e->y) >= 0 ? cur_resize : cur_arrow);
	if(!dragging || !(e->state & Button1Mask)) return;
	if(e->y >= win_h - bar_h && scroll_y + visible_rows() - 1 < ROWS) scroll_by(0, 1);
	if(e->y < grid_y() && scroll_y > 0 && dragging != 2) scroll_by(0, -1);
	if(!hit(fmin(e->x, grid_w() - 1), fmin(fmax(e->y, grid_y()), win_h - bar_h - 1), &c, &r) || r < 0) return;
	if(c < 0) c = scroll_x;
	if(dragging == 2) cx = c;
	else if(dragging == 3) cy = r;
	else cx = c, cy = r;
}

static void
run(void)
{
	XEvent ev;
	int redraw = 1;
	while(running) {
		if(redraw && !XPending(dpy)) {
			draw();
			redraw = 0;
		}
		/* a message goes away after 8 s: wait for the X connection only that long */
		if(*message && !XPending(dpy)) {
			struct pollfd p = { .fd = ConnectionNumber(dpy), .events = POLLIN };
			double left = 8 - (now() - message_time);
			if(left <= 0 || poll(&p, 1, (int)(left * 1000) + 10) == 0) {
				redraw = 1;
				continue;
			}
		}
		XNextEvent(dpy, &ev);
		if(XFilterEvent(&ev, None)) continue;
		switch(ev.type) {
		case Expose: redraw |= ev.xexpose.count == 0; continue;
		case ConfigureNotify:
			if(ev.xconfigure.width != win_w || ev.xconfigure.height != win_h) {
				win_w = ev.xconfigure.width, win_h = ev.xconfigure.height;
				cairo_xlib_surface_set_size(surface, win_w, win_h);
				redraw = 1;
			}
			continue;
		case FocusIn:
			if(ev.xfocus.detail == NotifyPointer) continue;
			if(xic) XSetICFocus(xic);
			focused = 1;
			break;
		case FocusOut:
			if(ev.xfocus.detail == NotifyPointer) continue;
			if(xic) XUnsetICFocus(xic);
			focused = 0;
			break;
		case KeyPress: on_key(&ev.xkey); break;
		case ButtonPress: on_button(&ev.xbutton); break;
		case ButtonRelease: dragging = 0, resizing = -1; break;
		case MotionNotify:
			while(XCheckTypedWindowEvent(dpy, win, MotionNotify, &ev));
			if(!dragging && resizing < 0) { on_motion(&ev.xmotion); continue; }
			on_motion(&ev.xmotion);
			break;
		case SelectionRequest: on_selection_request(&ev.xselectionrequest); continue;
		case SelectionNotify: on_selection_notify(&ev.xselection); break;
		case ClientMessage:
			if((Atom)ev.xclient.data.l[0] == a_wm_delete) {
				confirmed = confirm, confirm = 0;
				snprintf(this_keys, sizeof this_keys, "closing the window");
				if(guard('q')) running = 0;
			}
			break;
		default: continue;
		}
		redraw = 1;
	}
}

/* -------------------------------------------------------------------- main */

/* release everything, so leak checkers only report real leaks */
static void
cleanup(void)
{
	clear_all();
	for(int y = 0; y < ROWS; y++)
		for(int x = 0; x < COLS; x++) {
			free(memo[y][x].own);
			memo[y][x].own = NULL;
		}
	free(undo_log.v), free(redo_log.v);
	free(ed.s), free(mb.s);
	free(clip);
	clip = NULL;
	if(!dpy) return;
	g_object_unref(layout);
	g_object_unref(pctx);
	if(xic) {
		XIM im = XIMOfIC(xic);
		XDestroyIC(xic);
		XCloseIM(im);
	}
	XFreeCursor(dpy, cur_arrow);
	XFreeCursor(dpy, cur_resize);
	cairo_surface_destroy(surface);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	dpy = NULL;
}

static void
usage(void)
{
	fputs("usage: nebu [-f font] [-p] [file.csv | file.tsv | directory]\n"
	      "  -f font  pango font description (default \"" DEFAULT_FONT "\")\n"
	      "  -p       print the evaluated sheet to stdout and exit\n"
	      "keys are emacs's: F1 lists them, M-x runs any command\n", stderr);
	exit(2);
}

int
main(int argc, char **argv)
{
	int print = 0, opt, w, h;
	while((opt = getopt(argc, argv, "f:ph")) != -1)
		switch(opt) {
		case 'f': font_name = optarg; break;
		case 'p': print = 1; break;
		default: usage();
		}
	if(optind < argc - 1) usage();
	setlocale(LC_CTYPE, "");
	load(optind < argc ? argv[optind] : "untitled.csv");

	if(print) {
		if(is_dir) { fprintf(stderr, "nebu: %s is a directory\n", path); return 1; }
		if(*message && message_color == &c_error) fprintf(stderr, "nebu: %s\n", message);
		if(used_bounds(&w, &h)) write_grid(stdout, 0, 0, w - 1, h - 1, sep_for(path), 1);
		cleanup();
		return 0;
	}
	if(!(dpy = XOpenDisplay(NULL))) {
		fputs("nebu: cannot open display\n", stderr);
		return 1;
	}
	setup_x();
	update_title();
	run();
	cleanup();
	return 0;
}
