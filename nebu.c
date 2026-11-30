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
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
	c_ref      = RGB(0xffff66),
	c_ref_fill = RGBA(0xffff66, 0.08),
	c_error    = RGB(0xff6666),
	c_ok       = RGB(0x66ff66),
	c_dir      = RGB(0xcc66ff);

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

static void
set_cell(int x, int y, const char *s)
{
	if(x < 0 || y < 0 || x >= COLS || y >= ROWS) return;
	if(!s || !*s) {
		if(!cells[y][x]) return;
		free(cells[y][x]);
		cells[y][x] = NULL;
	} else {
		if(cells[y][x] && !strcmp(cells[y][x], s)) return;
		free(cells[y][x]);
		cells[y][x] = xstrdup(s);
	}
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
static Atom a_clipboard, a_utf8, a_targets, a_text, a_prop, a_wm_delete, a_net_name;

static double dpi = 96, line_h, char_w, pad, row_h, bar_h, rowhdr_w;
static double col_w[COLS];
static const char *font_name = DEFAULT_FONT;

static int cx, cy, ax_, ay_;   /* cursor and anchor */
static int scroll_x, scroll_y;
static int dragging, resizing = -1;
static double resize_x0, resize_w0;
static char message[512];
static const Color *message_color = &c_ref;
static int confirm, confirmed; /* pending destructive action, see guard() */
static char *clip;             /* our CLIPBOARD contents */
static int prompt;             /* 0, 'g' go to, 'o' open, 's' save as */
static int prompt_confirm;     /* enter was pressed once on a risky target */
static char pbuf[PATH_MAX];
static int running = 1;

#define SX (cx < ax_ ? cx : ax_)
#define EX (cx < ax_ ? ax_ : cx)
#define SY (cy < ay_ ? cy : ay_)
#define EY (cy < ay_ ? ay_ : cy)

static void
msg(const Color *c, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(message, sizeof message, fmt, ap);
	va_end(ap);
	message_color = c;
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
	is_dir = !stat(path, &st) && S_ISDIR(st.st_mode);
	cx = cy = ax_ = ay_ = scroll_x = scroll_y = 0;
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
	if(is_dir) { msg(&c_error, "this is a directory listing, use Ctrl+Shift+S to save it as a file"); return 0; }
	snprintf(tmp, sizeof tmp, "%s.XXXXXX", path);
	if((fd = mkstemp(tmp)) < 0 || !(f = fdopen(fd, "w"))) {
		msg(&c_error, "cannot save: %s", strerror(errno));
		if(fd >= 0) close(fd), unlink(tmp);
		return 0;
	}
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

/* unsaved changes: destructive actions must be requested twice */
static int
guard(int action)
{
	if(!dirty || confirmed == action) return 1;
	confirm = action;
	msg(&c_ref, "unsaved changes - repeat to discard them");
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
	if(k == V_ERR || !*name) { msg(&c_error, "cell holds no file name"); return 0; }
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
	is_dir = dirty = 0;
	cx = cy = ax_ = ay_ = scroll_x = scroll_y = 0;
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

/* --------------------------------------------------------------- clipboard */

static void
paste_text(const char *s, size_t len)
{
	int w, h, dropped;
	int x0 = SX, y0 = SY;
	/* clipboard data is tab separated (what other spreadsheets produce) */
	while(len && (s[len - 1] == '\n' || s[len - 1] == '\r')) len--;
	if(!len) { msg(&c_dim, "clipboard is empty"); return; }
	dropped = read_grid(s, len, x0, y0, '\t', &w, &h);
	cx = x0, cy = y0;
	ax_ = x0 + w - 1 < COLS ? x0 + w - 1 : COLS - 1;
	ay_ = y0 + h - 1 < ROWS ? y0 + h - 1 : ROWS - 1;
	if(dropped) msg(&c_error, "%d fields did not fit and were dropped", dropped);
	update_title();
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
	XSetSelectionOwner(dpy, a_clipboard, win, CurrentTime);
	msg(&c_ok, "copied %dx%d cells%s", x1 - SX + 1, y1 - SY + 1, values ? " as values" : "");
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
request_paste(void)
{
	if(XGetSelectionOwner(dpy, a_clipboard) == win && clip)
		paste_text(clip, strlen(clip));
	else
		XConvertSelection(dpy, a_clipboard, a_utf8, a_prop, win, CurrentTime);
}

static void
on_selection_notify(XSelectionEvent *e)
{
	Atom type;
	int format;
	unsigned long n, after;
	unsigned char *data = NULL;
	if(e->property == None) { msg(&c_dim, "clipboard is empty"); return; }
	if(XGetWindowProperty(dpy, win, e->property, 0, 0x1000000, True, AnyPropertyType,
		   &type, &format, &n, &after, &data) == Success && data) {
		if(type == XInternAtom(dpy, "INCR", False))
			msg(&c_error, "clipboard is too large to paste");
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
	while(scroll_x < cx && col_x(cx) + col_w[cx] > win_w) scroll_x++;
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
	if(py < bar_h || py >= win_h - bar_h) return 0;
	*r = py < grid_y() ? -1 : scroll_y + (int)((py - grid_y()) / row_h);
	if(*r >= ROWS) *r = ROWS - 1;
	if(px < rowhdr_w) { *c = -1; return 1; }
	for(*c = scroll_x, x = rowhdr_w; *c < COLS - 1 && x + col_w[*c] <= px; x += col_w[(*c)++]);
	return 1;
}

static int
border_at(double px, double py)
{
	if(py < bar_h || py >= grid_y()) return -1;
	for(int c = scroll_x; c < COLS; c++) {
		double x = col_x(c) + col_w[c];
		if(x > win_w + pad) break;
		if(fabs(px - x) <= pad) return c;
	}
	return -1;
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
	pango_layout_set_width(layout, -1);
	pango_layout_set_text(layout, s, -1);
	pango_layout_get_pixel_size(layout, &w, &h);
	return w;
}

/* x of the caret after the last character; for right-to-left text such as
 * Arabic the logical end is on the left */
static double
caret_x(const char *s)
{
	PangoRectangle r;
	char *valid = g_utf8_validate(s, -1, NULL) ? NULL : g_utf8_make_valid(s, -1);
	pango_layout_set_width(layout, -1);
	pango_layout_set_text(layout, valid ? valid : s, -1);
	pango_layout_get_cursor_pos(layout, (int)strlen(valid ? valid : s), &r, NULL);
	g_free(valid);
	return r.x / (double)PANGO_SCALE;
}

/* align: 0 left, 1 right, 2 center. text is clipped with an ellipsis */
static double
draw_text(cairo_t *cr, const char *s, double x, double y, double w, int align, const Color *c)
{
	int tw, th;
	char *valid = NULL;
	if(!*s || w <= 0) return 0;
	if(!g_utf8_validate(s, -1, NULL)) s = valid = g_utf8_make_valid(s, -1);
	pango_layout_set_text(layout, s, -1);
	pango_layout_set_width(layout, (int)(w * PANGO_SCALE));
	pango_layout_set_alignment(layout, align == 1 ? PANGO_ALIGN_RIGHT : align == 2 ? PANGO_ALIGN_CENTER : PANGO_ALIGN_LEFT);
	pango_layout_get_pixel_size(layout, &tw, &th);
	set_color(cr, c);
	cairo_move_to(cr, x, y + (row_h - th) / 2);
	pango_cairo_show_layout(cr, layout);
	g_free(valid);
	return tw;
}

static void
outline(cairo_t *cr, double x, double y, double w, double h, double lw, const Color *c, int dashed)
{
	double d = lw * 3;
	set_color(cr, c);
	cairo_set_line_width(cr, lw);
	cairo_set_dash(cr, &d, dashed, 0);
	cairo_rectangle(cr, x + lw / 2, y + lw / 2, w - lw, h - lw);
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
	return *x < win_w;
}

static void
draw(void)
{
	cairo_t *cr = cairo_create(surface);
	char buf[128];
	int rows = visible_rows(), k = V_EMPTY;
	double x, y, w, h, gw = 1, lw = fmax(1, round(dpi / 96));
	Rect ref;
	int has_ref = parse_formula(cells[cy][cx], &ref);

	pango_cairo_update_context(cr, pctx);
	pango_layout_context_changed(layout);
	cairo_push_group(cr);
	fill_rect(cr, 0, 0, win_w, win_h, &c_bg);

	/* --- cells */
	cairo_save(cr);
	cairo_rectangle(cr, 0, grid_y(), win_w, win_h - bar_h - grid_y());
	cairo_clip(cr);
	if(has_ref && range_box(ref.ax, ref.ay, ref.bx, ref.by, &x, &y, &w, &h))
		fill_rect(cr, x, y, w, h, &c_ref_fill);
	if(range_box(SX, SY, EX, EY, &x, &y, &w, &h))
		fill_rect(cr, x, y, w, h, &c_sel_fill);
	set_color(cr, &c_grid);
	for(int r = 0; r <= rows; r++)
		cairo_rectangle(cr, 0, grid_y() + r * row_h - gw, win_w, gw);
	for(int c = scroll_x; c < COLS && (x = col_x(c)) < win_w; c++)
		cairo_rectangle(cr, x + col_w[c] - gw, grid_y(), gw, win_h);
	cairo_fill(cr);
	for(int r = scroll_y; r < scroll_y + rows && r < ROWS; r++) {
		y = grid_y() + (r - scroll_y) * row_h;
		for(int c = scroll_x; c < COLS && (x = col_x(c)) < win_w; c++) {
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
		outline(cr, x, y, w, h, 2 * lw, &c_fg, 0);
	cairo_restore(cr);

	/* --- column header */
	y = bar_h;
	fill_rect(cr, 0, y, win_w, row_h, &c_hdr_bg);
	for(int c = scroll_x; c < COLS && (x = col_x(c)) < win_w; c++) {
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

	/* --- top bar: selection, file */
	fill_rect(cr, 0, 0, win_w, bar_h, &c_bg);
	if(SX == EX && SY == EY) fmt_ref(buf, sizeof buf, cx, cy);
	else fmt_rect(buf, sizeof buf, SX, SY, EX, EY);
	x = pad + draw_text(cr, buf, pad, (bar_h - row_h) / 2, rowhdr_w * 3, 0, &c_accent) + 3 * pad;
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
		x += draw_text(cr, p, x, (bar_h - row_h) / 2, win_w - x - 4 * pad, 0, is_dir ? &c_dir : &c_fg);
	}
	if(dirty) draw_text(cr, "*", x + pad, (bar_h - row_h) / 2, 4 * pad, 0, &c_ref);
	fill_rect(cr, 0, bar_h - lw, win_w, lw, &c_accent);

	/* --- bottom bar: cell content and result, or a message */
	y = win_h - bar_h;
	fill_rect(cr, 0, y, win_w, bar_h, &c_bg);
	fill_rect(cr, 0, y, win_w, lw, &c_grid);
	y += (bar_h - row_h) / 2;
	{
		const char *label = prompt == 'g' ? "go to" : prompt == 'o' ? "open" : prompt == 's' ? "save as" : NULL;
		const char *raw = label ? pbuf : cells[cy][cx] ? cells[cy][cx] : "";
		const char *res = !label && has_ref ? cell_text(cx, cy, &k) : NULL;
		const char *hint = prompt == 'g' ? "B500, C10:D20, 4000 or F    Esc cancels"
			: label ? "Tab completes    Esc cancels" : NULL;
		double avail = win_w - 2 * pad, rw = 0, tw, lx = pad, cx_;
		if(*message) rw = draw_text(cr, message, pad, y, avail, 1, message_color) + 3 * pad;
		else if(hint) rw = draw_text(cr, hint, win_w / 2.0, y, win_w / 2.0 - pad, 1, &c_dim) + 3 * pad;
		else if(res) {
			snprintf(buf, sizeof buf, "= \u2068%s\u2069", res); /* isolate rtl results */
			rw = draw_text(cr, buf, win_w / 2.0, y, win_w / 2.0 - pad, 1, k == V_ERR ? &c_error : &c_accent) + 3 * pad;
		}
		avail -= rw;
		if(label) {
			fill_rect(cr, 0, y - (bar_h - row_h) / 2, text_width(label) + 2 * pad, bar_h, &c_hdr_sel);
			lx = draw_text(cr, label, pad, y, avail, 0, &c_accent) + 3 * pad;
			avail -= lx - pad;
		}
		tw = text_width(raw);
		cx_ = caret_x(raw);
		cairo_save(cr);
		cairo_rectangle(cr, lx, y, avail, row_h);
		cairo_clip(cr);
		/* scroll long content so that the caret stays visible */
		x = cx_ + lw * 3 > avail ? lx + avail - cx_ - lw * 3 : lx;
		if(cx_ < tw && x + cx_ < lx + lw * 3) x = lx + lw * 3 - cx_; /* caret on the left (rtl) */
		draw_text(cr, raw, x, y, tw + 2, 0, has_ref && !label ? &c_accent : &c_fg);
		fill_rect(cr, x + cx_ + (cx_ < tw ? -lw * 2.5 : lw), y + (row_h - line_h) / 2, lw * 1.5, line_h, &c_accent);
		cairo_restore(cr);
	}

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
	cx += dx, cy += dy;
	if(cx < 0) cx = 0;
	if(cy < 0) cy = 0;
	if(cx >= COLS) cx = COLS - 1;
	if(cy >= ROWS) cy = ROWS - 1;
	if(!extend) ax_ = cx, ay_ = cy;
	ensure_visible();
}

static void
set_cursor(int x, int y)
{
	move(x - cx, y - cy, 0);
}

static void
insert_text(const char *s)
{
	const char *old = cells[cy][cx] ? cells[cy][cx] : "";
	char *n = xmalloc(strlen(old) + strlen(s) + 1);
	sprintf(n, "%s%s", old, s);
	set_cell(cx, cy, n);
	free(n);
	ax_ = cx, ay_ = cy;
	update_title();
}

static void
erase(void)
{
	char *s = cells[cy][cx], *n;
	size_t len;
	if(SX != EX || SY != EY) { clear_selection(); return; }
	if(!s) return;
	n = xstrdup(s);
	len = strlen(n);
	while(len && (n[--len] & 0xc0) == 0x80); /* drop one utf-8 sequence */
	n[len] = 0;
	set_cell(cx, cy, n);
	free(n);
	update_title();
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
	set_cursor(x, y);
	update_title();
}

/* shift+enter: the cursor cell receives a reference to the rest of the selection */
static void
inject(void)
{
	int ax = SX, ay = SY, bx = EX, by = EY;
	if(ax == bx && ay == by) return;
	if(ay != by) {
		if(cy == by) by--;
		else if(cy == ay) ay++;
		else { msg(&c_error, "cursor must be on the selection edge"); return; }
	} else {
		if(cx == bx) bx--;
		else if(cx == ax) ax++;
	}
	write_ref(cx, cy, ax, ay, bx, by);
}

/* ctrl+arrow: jump to the edge of the current block of data */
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

/* ------------------------------------------------------------------ prompt */


static void
prompt_start(int kind)
{
	char dir[PATH_MAX];
	prompt = kind, prompt_confirm = 0, pbuf[0] = 0;
	if(kind == 'g') return;
	if(kind == 's' && !is_dir) { snprintf(pbuf, sizeof pbuf, "%s", pretty_path()); return; }
	base_dir(dir);
	snprintf(pbuf, sizeof pbuf, "%s%s", tilde(dir), strcmp(dir, "/") ? "/" : "");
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
	set_cursor(x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1);
	ax_ = x0 < x1 ? x1 : x0, ay_ = y0 < y1 ? y1 : y0;
	return 1;
}

static void
expand(const char *in, char *out)
{
	if(in[0] == '~' && (in[1] == '/' || !in[1]) && getenv("HOME"))
		snprintf(out, PATH_MAX, "%s%s", getenv("HOME"), in + 1);
	else
		snprintf(out, PATH_MAX, "%s", in);
}

/* tab: complete the file name in pbuf as far as it is unambiguous */
static void
complete(void)
{
	char ex[PATH_MAX], dir[PATH_MAX], lcp[NAME_MAX + 2] = "", list[256] = "", full[PATH_MAX * 2];
	const char *base, *slash;
	size_t blen, n = 0;
	int is_d = 0;
	DIR *d;
	struct dirent *e;
	struct stat st;
	expand(pbuf, ex);
	slash = strrchr(ex, '/');
	if(!slash) snprintf(dir, sizeof dir, "."), base = ex;
	else snprintf(dir, sizeof dir, "%.*s", slash == ex ? 1 : (int)(slash - ex), ex), base = slash + 1;
	blen = strlen(base);
	if(!(d = opendir(dir))) return;
	while((e = readdir(d))) {
		if(strncmp(e->d_name, base, blen) || !strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		if(e->d_name[0] == '.' && base[0] != '.') continue;
		if(!n++) snprintf(lcp, sizeof lcp, "%s", e->d_name);
		else for(size_t i = 0; lcp[i]; i++)
			if(lcp[i] != e->d_name[i]) { lcp[i] = 0; break; }
		if(strlen(list) + strlen(e->d_name) + 4 < sizeof list)
			strcat(strcat(list, e->d_name), "  ");
		snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
		is_d = !stat(full, &st) && S_ISDIR(st.st_mode);
	}
	closedir(d);
	if(!n) { msg(&c_error, "no match"); return; }
	if(strlen(pbuf) + strlen(lcp) - blen + 2 < sizeof pbuf) {
		strcat(pbuf, lcp + blen);
		if(n == 1 && is_d) strcat(pbuf, "/");
	}
	if(n > 1) msg(&c_dim, "%s", list);
}

static int
prompt_accept(void)
{
	char abs[PATH_MAX], old[PATH_MAX], ex[PATH_MAX];
	struct stat st;
	int old_dir = is_dir;
	if(prompt == 'g') {
		if(!go_to(pbuf)) { msg(&c_error, "not a cell: %s", pbuf); return 0; }
		return 1;
	}
	if(!*pbuf) return 1;
	expand(pbuf, ex);
	if(ex[0] != '/') { /* relative to the directory of the current file */
		char dir[PATH_MAX], rel[PATH_MAX * 2];
		base_dir(dir);
		snprintf(rel, sizeof rel, "%s/%s", dir, ex);
		snprintf(ex, sizeof ex, "%s", rel);
	}
	absolutize(ex, abs);
	if(prompt == 'o') {
		if(dirty && !prompt_confirm) {
			prompt_confirm = 1;
			msg(&c_ref, "unsaved changes - Enter again to discard them");
			return 0;
		}
		load(abs);
		return 1;
	}
	/* save as */
	if(!stat(abs, &st) && S_ISDIR(st.st_mode)) { msg(&c_error, "that is a directory"); return 0; }
	if(!stat(abs, &st) && strcmp(abs, path) && !prompt_confirm) {
		prompt_confirm = 1;
		msg(&c_ref, "%s exists - Enter again to overwrite it", tilde(abs));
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
prompt_key(KeySym ks, const char *buf, int n, int ctrl)
{
	size_t len = strlen(pbuf);
	switch(ks) {
	case XK_Escape: prompt = 0; return;
	case XK_Return: case XK_KP_Enter: if(prompt_accept()) prompt = 0; return;
	case XK_Tab: if(prompt != 'g') complete(); return;
	case XK_BackSpace:
		while(len && (pbuf[--len] & 0xc0) == 0x80);
		pbuf[len] = 0, prompt_confirm = 0;
		return;
	}
	if(ctrl && (ks == XK_u || ks == XK_U)) { pbuf[0] = 0, prompt_confirm = 0; return; }
	if(!ctrl && n > 0 && (unsigned char)buf[0] >= 0x20 && buf[0] != 0x7f && len + n < sizeof pbuf - 1) {
		strcat(pbuf, buf);
		prompt_confirm = 0;
	}
}

/* --------------------------------------------------------------- x11 setup */

static void
setup_font(void)
{
	PangoFontDescription *fd = pango_font_description_from_string(font_name);
	PangoFontMetrics *m;
	PangoFontMap *fm = pango_cairo_font_map_get_default();
	pctx = pango_font_map_create_context(fm);
	pango_cairo_context_set_resolution(pctx, dpi);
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
	rowhdr_w = round(char_w * 4 + 2 * pad);
	for(int i = 0; i < COLS; i++) col_w[i] = round(char_w * 12 + 2 * pad);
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
	a_wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	XSetWMProtocols(dpy, win, &a_wm_delete, 1);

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
on_key(XKeyEvent *e)
{
	char buf[64];
	KeySym ks = NoSymbol;
	Status st;
	int n, ctrl = e->state & ControlMask, shift = e->state & ShiftMask, alt = e->state & Mod1Mask;

	if(xic) n = Xutf8LookupString(xic, e, buf, sizeof buf - 1, &ks, &st);
	else n = XLookupString(e, buf, sizeof buf - 1, &ks, NULL);
	buf[n > 0 ? n : 0] = 0;
	if(ks == XK_Shift_L || ks == XK_Shift_R || ks == XK_Control_L || ks == XK_Control_R ||
		ks == XK_Alt_L || ks == XK_Alt_R || ks == XK_Super_L || ks == XK_Super_R ||
		ks == XK_ISO_Level3_Shift || ks == XK_Caps_Lock)
		return;
	message[0] = 0;
	confirmed = confirm, confirm = 0;

	if(prompt) { prompt_key(ks, buf, n, ctrl); return; }
	if(ctrl) {
		switch(ks) {
		case XK_n: case XK_N: if(guard('n')) new_sheet(); return;
		case XK_o: case XK_O: prompt_start('o'); return;
		case XK_r: case XK_R: if(guard('r')) reload(); return;
		case XK_g: case XK_G: prompt_start('g'); return;
		case XK_s: case XK_S: if(shift) prompt_start('s'); else save(); return;
		case XK_Up: case XK_KP_Up: jump(0, -1, shift); return;
		case XK_Down: case XK_KP_Down: jump(0, 1, shift); return;
		case XK_Left: case XK_KP_Left: jump(-1, 0, shift); return;
		case XK_Right: case XK_KP_Right: jump(1, 0, shift); return;
		case XK_q: case XK_Q: if(guard('q')) running = 0; return;
		case XK_c: case XK_C: copy(shift); return;
		case XK_x: case XK_X: copy(0); clear_selection(); return;
		case XK_v: case XK_V: request_paste(); return;
		case XK_a: case XK_A: select_all(); return;
		case XK_slash: case XK_KP_Divide: open_parent(); return;
		case XK_Return: case XK_KP_Enter: open_cursor(shift); return;
		case XK_Home: set_cursor(0, 0); return;
		case XK_End: { int w, h; used_bounds(&w, &h); set_cursor(w ? w - 1 : 0, h ? h - 1 : 0); } return;
		}
		return;
	}
	switch(ks) {
	case XK_Up: case XK_KP_Up: move(0, -1, shift); return;
	case XK_Down: case XK_KP_Down: move(0, 1, shift); return;
	case XK_Left: case XK_KP_Left: move(-1, 0, shift); return;
	case XK_Right: case XK_KP_Right: move(1, 0, shift); return;
	case XK_Page_Up: case XK_KP_Page_Up: move(0, -visible_rows() + 1, shift); return;
	case XK_Page_Down: case XK_KP_Page_Down: move(0, visible_rows() - 1, shift); return;
	case XK_Home: case XK_KP_Home: move(-cx, 0, shift); return;
	case XK_End: case XK_KP_End: move(COLS - 1 - cx, 0, shift); return;
	case XK_Tab: move(1, 0, 0); return;
	case XK_ISO_Left_Tab: move(-1, 0, 0); return;
	case XK_Return: case XK_KP_Enter:
		if(shift) inject();
		else move(0, 1, 0);
		return;
	case XK_Escape: ax_ = cx, ay_ = cy; return;
	case XK_BackSpace: erase(); return;
	case XK_Delete: case XK_KP_Delete: clear_selection(); return;
	}
	if(n > 0 && !alt && (unsigned char)buf[0] >= 0x20 && buf[0] != 0x7f)
		insert_text(buf);
}

static void
on_button(XButtonEvent *e)
{
	int c, r, b;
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
	if(e->button == Button3) {
		if(c >= 0 && r >= 0) write_ref(c, r, SX, SY, EX, EY);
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
		return;
	}
	XDefineCursor(dpy, win, border_at(e->x, e->y) >= 0 ? cur_resize : cur_arrow);
	if(!dragging || !(e->state & Button1Mask)) return;
	if(e->y >= win_h - bar_h && scroll_y + visible_rows() - 1 < ROWS) scroll_by(0, 1);
	if(e->y < grid_y() && scroll_y > 0 && dragging != 2) scroll_by(0, -1);
	if(!hit(e->x, fmin(fmax(e->y, grid_y()), win_h - bar_h - 1), &c, &r) || r < 0) return;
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
		case FocusIn: if(xic) XSetICFocus(xic); continue;
		case FocusOut: if(xic) XUnsetICFocus(xic); continue;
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
	      "  -p       print the evaluated sheet to stdout and exit\n", stderr);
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
