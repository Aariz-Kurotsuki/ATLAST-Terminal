#define _GNU_SOURCE
#include "termview.h"
#include <vterm.h>
#include <cairo.h>
#include <pango/pangocairo.h>
#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <pty.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <signal.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

typedef struct {
    VTermScreenCell *cells;
    int cols;
} HistLine;

typedef struct {
    HistLine **lines;
    int cap;
    int count;
    int start;
} History;

typedef struct {
    long row;
    int start_col;
    int end_col;
} MtMatch;

/* Kitty-style smooth cursor trail: recent cursor cells fade out. */
#define MT_TRAIL_MAX 16
#define MT_TRAIL_DECAY 0.65 /* seconds (kitty cursor_trail_decay 0.12 0.65) */
#define MT_TRAIL_FRAME_MS 28

typedef struct {
    int row, col;
    gint64 born_us;
} MtTrailPoint;

/* Kitty graphics protocol image displayed over the text grid. */
#define MT_IMAGE_MAX 16

typedef struct {
    GdkPixbuf *pixbuf;
    long anchor_row;   /* combined line index of the top edge */
    int col, cols, rows;
    gboolean alt;      /* belongs to the alternate screen */
    int id;            /* kitty image id (0 if none) */
} MtImage;

struct MtTerm {
    MtConfig *cfg;
    MtTheme theme;
    GtkWidget *widget;
    GtkAccelGroup *accel;
    VTerm *vt;
    VTermScreen *screen;
    int pty_fd;
    GPid pid;
    GIOChannel *io;
    guint io_watch;
    guint io_out_watch;
    guint child_watch;
    guint blink_timer;
    GByteArray *outbuf;
    gboolean dead;
    gboolean closing;
    gboolean child_exited;
    int exit_status;

    int rows, cols;
    double cell_w, cell_h, baseline, text_y_off;
    PangoFontDescription *font_desc;
    double font_size;
    double zoom;

    gboolean focused;
    gboolean cursor_visible;
    gboolean cursor_shape_known;
    int cursor_shape; /* 0 block, 1 bar, 2 underline */
    gboolean blink_enabled;
    gboolean blink_on;
    int cursor_row, cursor_col;
    gboolean altscreen;
    int mouse_mode; /* VTERM_PROP_MOUSE_NONE / CLICK / DRAG / MOVE */
    pid_t mode_pgid; /* foreground job that enabled those modes (0 = none) */
    MtTrailPoint trail[MT_TRAIL_MAX];
    int trail_len;
    guint trail_timer;

    GPtrArray *images;
    GByteArray *inbuf; /* partial kitty graphics APC sequence */

    History hist;
    int scroll_offset;
    VTermScreenCell *rowbuf;

    char *title;

    gboolean flash_active;
    guint flash_timer;

    /* selection, rows are combined coordinates: 0 .. hist.count + rows - 1 */
    gboolean sel_active;
    gboolean sel_dragging;
    long sel_r1, sel_c1, sel_r2, sel_c2;

    /* search */
    char *search_query;
    GPtrArray *matches;
    int match_index;

    MtTermCallbacks cb;
};

static void term_update_metrics(MtTerm *t);
static void term_resize_grid(MtTerm *t);
static void term_redraw(MtTerm *t);
static void term_search_recompute(MtTerm *t);
static char *term_get_selection_text(MtTerm *t);
static void term_scroll_to_offset(MtTerm *t, int offset);
static void term_trail_push(MtTerm *t, int row, int col);
static gboolean term_trail_tick(gpointer data);
static void term_clear_images(MtTerm *t);
static void term_clear_images_screen(MtTerm *t, int mode);
static void term_clear_images_alt(MtTerm *t);
static void term_sync_modes(MtTerm *t);

static void default_cell(VTermScreenCell *c) {
    memset(c, 0, sizeof *c);
    c->chars[0] = ' ';
    c->width = 1;
    c->fg.type = VTERM_COLOR_RGB | VTERM_COLOR_DEFAULT_FG;
    c->bg.type = VTERM_COLOR_RGB | VTERM_COLOR_DEFAULT_BG;
}

/* ---------- pty / vterm plumbing ---------- */

static void pty_schedule_write(MtTerm *t);

static gboolean io_out_cb(GIOChannel *ch, GIOCondition cond, gpointer data) {
    MtTerm *t = data;
    (void)ch;
    if (t->dead || t->pty_fd < 0) {
        t->io_out_watch = 0;
        return G_SOURCE_REMOVE;
    }
    if (cond & (G_IO_ERR | G_IO_HUP)) {
        g_byte_array_set_size(t->outbuf, 0);
        t->io_out_watch = 0;
        return G_SOURCE_REMOVE;
    }
    while (t->outbuf->len > 0) {
        ssize_t n = write(t->pty_fd, t->outbuf->data, t->outbuf->len);
        if (n > 0) {
            g_byte_array_remove_range(t->outbuf, 0, (guint)n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            g_byte_array_set_size(t->outbuf, 0);
            break;
        }
    }
    if (t->outbuf->len == 0) {
        t->io_out_watch = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void pty_schedule_write(MtTerm *t) {
    if (t->dead || t->pty_fd < 0 || t->outbuf->len == 0) return;
    if (!t->io) return;
    if (t->io_out_watch) return;
    t->io_out_watch = g_io_add_watch(t->io, G_IO_OUT | G_IO_ERR | G_IO_HUP, io_out_cb, t);
}

static void output_cb(const char *s, size_t len, void *user) {
    MtTerm *t = user;
    if (t->dead || t->pty_fd < 0 || len == 0) return;
    if (t->outbuf->len == 0) {
        ssize_t n = write(t->pty_fd, s, len);
        if (n < 0) {
            if (errno == EINTR) {
                n = 0;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                n = 0;
            } else {
                return;
            }
        }
        if ((size_t)n < len) {
            g_byte_array_append(t->outbuf, (const guint8 *)s + n, (guint)(len - (size_t)n));
            pty_schedule_write(t);
        }
    } else {
        g_byte_array_append(t->outbuf, (const guint8 *)s, (guint)len);
        pty_schedule_write(t);
    }
}

static void history_free(MtTerm *t) {
    History *h = &t->hist;
    if (h->lines) {
        for (int i = 0; i < h->count; i++) {
            HistLine *line = h->lines[(h->start + i) % h->cap];
            if (line) {
                g_free(line->cells);
                g_free(line);
            }
        }
        g_free(h->lines);
    }
    h->lines = NULL;
    h->count = 0;
    h->start = 0;
    h->cap = 0;
}

static void history_clear(MtTerm *t) {
    History *h = &t->hist;
    if (!h->lines) return;
    for (int i = 0; i < h->count; i++) {
        HistLine *line = h->lines[(h->start + i) % h->cap];
        if (line) {
            g_free(line->cells);
            g_free(line);
        }
        h->lines[(h->start + i) % h->cap] = NULL;
    }
    h->count = 0;
    h->start = 0;
    t->scroll_offset = 0;
}

static void history_init(MtTerm *t) {
    History *h = &t->hist;
    memset(h, 0, sizeof *h);
    h->cap = t->cfg->scrollback;
    if (h->cap < 0) h->cap = 0;
    if (h->cap > 0) {
        h->lines = g_new0(HistLine *, h->cap);
    }
}

static HistLine *history_at(MtTerm *t, long index) {
    History *h = &t->hist;
    if (index < 0 || index >= h->count) return NULL;
    return h->lines[(h->start + (int)index) % h->cap];
}

static void search_shift(MtTerm *t, long shift) {
    if (!t->matches) return;
    for (int i = (int)t->matches->len - 1; i >= 0; i--) {
        MtMatch *m = g_ptr_array_index(t->matches, i);
        m->row += shift;
        if (m->row < 0) {
            g_free(m);
            g_ptr_array_remove_index(t->matches, i);
            if (t->match_index >= i) t->match_index--;
        }
    }
    if (t->matches->len == 0) t->match_index = -1;
}

static void history_push(MtTerm *t, int cols, const VTermScreenCell *cells) {
    History *h = &t->hist;
    if (h->cap <= 0 || !h->lines) return;
    HistLine *line = g_new0(HistLine, 1);
    line->cols = cols;
    line->cells = g_new(VTermScreenCell, MAX(cols, 1));
    for (int c = 0; c < cols; c++) {
        line->cells[c] = cells[c];
        if (line->cells[c].chars[0] == 0) {
            uint32_t keep_w = line->cells[c].width;
            VTermColor fg = line->cells[c].fg, bg = line->cells[c].bg;
            VTermScreenCellAttrs attrs = line->cells[c].attrs;
            default_cell(&line->cells[c]);
            line->cells[c].width = keep_w ? (char)keep_w : 1;
            line->cells[c].fg = fg;
            line->cells[c].bg = bg;
            line->cells[c].attrs = attrs;
        }
    }
    gboolean overflow = (h->count == h->cap);
    if (!overflow) {
        h->lines[(h->start + h->count) % h->cap] = line;
        h->count++;
    } else {
        HistLine *old = h->lines[h->start];
        if (old) {
            g_free(old->cells);
            g_free(old);
        }
        h->lines[h->start] = line;
        h->start = (h->start + 1) % h->cap;
    }
    long shift = overflow ? -1 : 0;
    if (t->sel_active) {
        t->sel_r1 += shift;
        t->sel_r2 += shift;
        if (t->sel_r2 < 0) {
            t->sel_active = FALSE;
            t->sel_dragging = FALSE;
        } else {
            if (t->sel_r1 < 0) {
                t->sel_r1 = 0;
                t->sel_c1 = 0;
            }
        }
    }
    search_shift(t, shift);
    if (t->scroll_offset > 0) {
        t->scroll_offset++;
        if (t->scroll_offset > h->count) t->scroll_offset = h->count;
    }
}

static int screen_damage_cb(VTermRect rect, void *user) {
    (void)rect;
    MtTerm *t = user;
    if (t && t->widget) term_redraw(t);
    return 1;
}

static int screen_moverect_cb(VTermRect dest, VTermRect src, void *user) {
    (void)dest; (void)src;
    MtTerm *t = user;
    if (t) t->trail_len = 0;
    if (t && t->widget) term_redraw(t);
    return 1;
}

static int screen_movecursor_cb(VTermPos pos, VTermPos oldpos, int visible, void *user) {
    (void)oldpos;
    MtTerm *t = user;
    if (!t) return 1;
    /* Trail points are recorded from user key presses, not from cursor moves
     * made by programs redrawing prompts or suggestions. */
    t->cursor_row = pos.row;
    t->cursor_col = pos.col;
    if (visible >= 0) t->cursor_visible = visible != 0;
    if (t->widget) term_redraw(t);
    return 1;
}

static int map_cursor_shape(int num) {
    /* DECSCUSR: 0/1 blinking block, 2 steady block, 3 blink underline, 4 steady underline, 5 blink bar, 6 steady bar */
    switch (num) {
        case 3: case 4: return 2;
        case 5: case 6: return 1;
        default: return 0;
    }
}

static int screen_settermprop_cb(VTermProp prop, VTermValue *val, void *user) {
    MtTerm *t = user;
    if (!t || !val) return 1;
    switch (prop) {
        case VTERM_PROP_CURSORVISIBLE:
            t->cursor_visible = val->boolean != 0;
            if (t->pty_fd >= 0) t->mode_pgid = tcgetpgrp(t->pty_fd);
            if (t->widget) term_redraw(t);
            break;
        case VTERM_PROP_CURSORBLINK:
            t->blink_enabled = val->boolean != 0;
            if (!t->blink_enabled) t->blink_on = TRUE;
            if (t->widget) term_redraw(t);
            break;
        case VTERM_PROP_ALTSCREEN: {
            gboolean on = val->boolean != 0;
            /* The alt screen owns its own images; leaving it discards them. */
            if (t->altscreen && !on) term_clear_images_alt(t);
            t->altscreen = on;
            if (on && t->pty_fd >= 0) t->mode_pgid = tcgetpgrp(t->pty_fd);
            if (t->widget) term_redraw(t);
            break;
        }
        case VTERM_PROP_CURSORSHAPE:
            t->cursor_shape = map_cursor_shape(val->number);
            t->cursor_shape_known = TRUE;
            if (t->widget) term_redraw(t);
            break;
        case VTERM_PROP_MOUSE:
            t->mouse_mode = (int)val->number;
            /* Remember who asked for it so we can tell when that job is gone. */
            if (t->pty_fd >= 0 && (t->mouse_mode != VTERM_PROP_MOUSE_NONE || t->altscreen || !t->cursor_visible))
                t->mode_pgid = tcgetpgrp(t->pty_fd);
            break;
        case VTERM_PROP_TITLE: {
            char *title = g_strndup(val->string.str ? val->string.str : "", val->string.len);
            if (!t->title || g_strcmp0(t->title, title) != 0) {
                g_free(t->title);
                t->title = title;
                if (t->cb.on_title) t->cb.on_title(t, t->cb.user_data);
            } else {
                g_free(title);
            }
            break;
        }
        default:
            break;
    }
    return 1;
}

static int screen_bell_cb(void *user) {
    MtTerm *t = user;
    if (t && t->cb.on_bell) t->cb.on_bell(t, t->cb.user_data);
    return 1;
}

static int screen_resize_cb(int rows, int cols, void *user) {
    (void)rows; (void)cols; (void)user;
    return 1;
}

static int screen_sb_pushline_cb(int cols, const VTermScreenCell *cells, void *user) {
    MtTerm *t = user;
    if (!t || t->altscreen) return 1;
    history_push(t, cols, cells);
    return 1;
}

static int screen_sb_popline_cb(int cols, VTermScreenCell *cells, void *user) {
    (void)cols; (void)cells; (void)user;
    return 0;
}

static int screen_sb_clear_cb(void *user) {
    MtTerm *t = user;
    if (!t) return 1;
    history_clear(t);
    if (t->widget) term_redraw(t);
    return 1;
}

static VTermScreenCallbacks screen_cbs = {
    .damage = screen_damage_cb,
    .moverect = screen_moverect_cb,
    .movecursor = screen_movecursor_cb,
    .settermprop = screen_settermprop_cb,
    .bell = screen_bell_cb,
    .resize = screen_resize_cb,
    .sb_pushline = screen_sb_pushline_cb,
    .sb_popline = screen_sb_popline_cb,
    .sb_clear = screen_sb_clear_cb,
};

static void mt_image_free(gpointer data) {
    MtImage *im = data;
    if (!im) return;
    if (im->pixbuf) g_object_unref(im->pixbuf);
    g_free(im);
}

/* Remove every kitty image belonging to the alternate screen. Called when
 * the app leaves the alt screen so its graphics cannot leak onto the shell. */
static void term_clear_images_alt(MtTerm *t) {
    if (!t || !t->images) return;
    gboolean changed = FALSE;
    for (int i = (int)t->images->len - 1; i >= 0; i--) {
        MtImage *im = g_ptr_array_index(t->images, (guint)i);
        if (im && im->alt) {
            g_ptr_array_remove_index(t->images, (guint)i);
            changed = TRUE;
        }
    }
    if (changed && t->widget) term_redraw(t);
}

/* Remove images painted on the screen that intersect the region erased by
 * CSI J (erase display). mode: 0 = cursor to end of screen, 1 = start of
 * screen to cursor, 2/3 = whole screen. Images wholly outside the erased
 * area survive (e.g. a logo above a shell prompt that redraws its line). */
static void term_clear_images_screen(MtTerm *t, int mode) {
    if (!t || !t->images) return;
    long top = (long)t->hist.count - t->scroll_offset;
    long cur_abs = top + t->cursor_row;
    gboolean changed = FALSE;
    for (int i = (int)t->images->len - 1; i >= 0; i--) {
        MtImage *im = g_ptr_array_index(t->images, (guint)i);
        if (!im || im->alt != t->altscreen) continue;
        long im_top = im->anchor_row;
        long im_bottom = im->anchor_row + im->rows - 1;
        gboolean hit = FALSE;
        if (mode >= 2) {
            hit = TRUE;
        } else if (mode == 1) {
            if (im_top < cur_abs) hit = TRUE;
            else if (im_top == cur_abs && im->col <= t->cursor_col) hit = TRUE;
        } else {
            if (im_bottom > cur_abs) hit = TRUE;
            else if (im_bottom == cur_abs &&
                     t->cursor_col < im->col + im->cols) hit = TRUE;
        }
        if (hit) {
            g_ptr_array_remove_index(t->images, (guint)i);
            changed = TRUE;
        }
    }
    if (t->trail_len) {
        t->trail_len = 0;
        changed = TRUE;
    }
    if (changed && t->widget) term_redraw(t);
}

static void draw_images(MtTerm *t, cairo_t *cr) {
    if (!t || !t->images || t->images->len == 0 || !t->cfg) return;
    double pad = t->cfg->padding;
    long top = (long)t->hist.count - t->scroll_offset;
    for (guint i = 0; i < t->images->len; i++) {
        MtImage *im = g_ptr_array_index(t->images, i);
        if (!im || !im->pixbuf || im->alt != t->altscreen) continue;
        long screen_row = im->anchor_row - top;
        if (screen_row + im->rows <= 0 || screen_row >= t->rows) continue;
        double x = pad + im->col * t->cell_w;
        double y = pad + screen_row * t->cell_h;
        double w = im->cols * t->cell_w;
        double h = im->rows * t->cell_h;
        int pw = gdk_pixbuf_get_width(im->pixbuf);
        int ph = gdk_pixbuf_get_height(im->pixbuf);
        if (pw <= 0 || ph <= 0 || w <= 0 || h <= 0) continue;
        cairo_save(cr);
        cairo_rectangle(cr, pad, pad, t->cols * t->cell_w, t->rows * t->cell_h);
        cairo_clip(cr);
        cairo_translate(cr, x, y);
        cairo_scale(cr, w / pw, h / ph);
        gdk_cairo_set_source_pixbuf(cr, im->pixbuf, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
        cairo_restore(cr);
    }
}

static int kitty_ctl_int(const char *v, size_t len, int def) {
    if (len == 0 || len > 9) return def;
    int n = 0;
    for (size_t i = 0; i < len; i++) {
        if (v[i] < '0' || v[i] > '9') return def;
        n = n * 10 + (v[i] - '0');
    }
    return n;
}

/* Handle a kitty graphics APC: ESC _ G <control> [; <base64 payload>] ESC \.
 * Supports kitty-direct file paths (t=f) and direct PNG data (t=d). */
static void kitty_graphics_apc(MtTerm *t, const char *data, size_t len) {
    if (!t || !data || len == 0 || !t->images) return;
    const char *semi = memchr(data, ';', len);
    size_t ctllen = semi ? (size_t)(semi - data) : len;
    const char *payload = semi ? semi + 1 : NULL;
    size_t paylen = semi ? len - ctllen - 1 : 0;

    char action = 0, tflag = 0, dflag = 0;
    int cols = 0, rows = 0, imgid = 0, fmt = 0;
    size_t pos = 0;
    while (pos < ctllen) {
        size_t end = pos;
        while (end < ctllen && data[end] != ',') end++;
        if (end - pos >= 3 && data[pos + 1] == '=') {
            char key = data[pos];
            const char *v = data + pos + 2;
            size_t vlen = end - pos - 2;
            if (key == 'a' && vlen) action = v[0];
            else if (key == 't' && vlen) tflag = v[0];
            else if (key == 'd' && vlen) dflag = v[0];
            else if (key == 'c') cols = kitty_ctl_int(v, vlen, 0);
            else if (key == 'r') rows = kitty_ctl_int(v, vlen, 0);
            else if (key == 'i') imgid = kitty_ctl_int(v, vlen, 0);
            else if (key == 'f') fmt = kitty_ctl_int(v, vlen, 0);
        }
        pos = end + 1;
    }
    /* Capability query: answer honestly. We decode PNG payloads (f=100) and
     * file paths (t=f); raw RGB/RGBA (f=24/f=32) is refused, which keeps
     * clients on the path we can actually render. */
    if (action == 'q') {
        gboolean ok = (tflag == 'f' || fmt == 0 || fmt == 100);
        char reply[64];
        int n;
        if (imgid > 0)
            n = snprintf(reply, sizeof reply, "\x1b_Gi=%d;%s\x1b\\", imgid, ok ? "OK" : "ENOTSUP");
        else
            n = snprintf(reply, sizeof reply, "\x1b_G;%s\x1b\\", ok ? "OK" : "ENOTSUP");
        if (n > 0) output_cb(reply, (size_t)n, t);
        return;
    }
    /* Delete images: a=d with d=a (all) or d=i,i=<id> (one). */
    if (action == 'd') {
        if (dflag == 'a' || (!dflag && imgid <= 0)) {
            term_clear_images(t);
        } else if (imgid > 0) {
            for (int i = (int)t->images->len - 1; i >= 0; i--) {
                MtImage *im = g_ptr_array_index(t->images, (guint)i);
                if (im && im->id == imgid) g_ptr_array_remove_index(t->images, (guint)i);
            }
            if (t->widget) term_redraw(t);
        }
        return;
    }
    if (action && action != 'T' && action != 't') return;
    if (!payload || paylen == 0) return;

    char *b64 = g_strndup(payload, paylen);
    gsize decoded_len = 0;
    guchar *decoded = g_base64_decode(b64, &decoded_len);
    g_free(b64);
    if (!decoded) return;

    GdkPixbuf *pb = NULL;
    if (tflag == 'f') {
        char *path = g_strndup((const char *)decoded, decoded_len);
        pb = gdk_pixbuf_new_from_file(path, NULL);
        g_free(path);
    } else {
        GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
        if (gdk_pixbuf_loader_write(loader, decoded, decoded_len, NULL) &&
            gdk_pixbuf_loader_close(loader, NULL)) {
            pb = gdk_pixbuf_loader_get_pixbuf(loader);
            if (pb) g_object_ref(pb);
        } else {
            gdk_pixbuf_loader_close(loader, NULL);
        }
        g_object_unref(loader);
    }
    g_free(decoded);
    if (!pb) return;

    int pw = gdk_pixbuf_get_width(pb);
    int ph = gdk_pixbuf_get_height(pb);
    if (pw <= 0 || ph <= 0) {
        g_object_unref(pb);
        return;
    }
    double cw = t->cell_w > 0 ? t->cell_w : 8.0;
    double ch = t->cell_h > 0 ? t->cell_h : 16.0;
    if (cols <= 0 && rows <= 0) {
        cols = MAX(1, (int)(pw / cw));
        rows = MAX(1, (int)(ph / ch));
    } else if (cols > 0 && rows <= 0) {
        rows = MAX(1, (int)lround((double)cols * cw * ph / pw / ch));
    } else if (rows > 0 && cols <= 0) {
        cols = MAX(1, (int)lround((double)rows * ch * pw / ph / cw));
    }
    if (cols > 1000) cols = 1000;
    if (rows > 1000) rows = 1000;

    MtImage *im = g_new0(MtImage, 1);
    im->pixbuf = pb;
    im->anchor_row = (long)t->hist.count - t->scroll_offset + t->cursor_row;
    im->col = t->cursor_col;
    im->cols = cols;
    im->rows = rows;
    im->alt = t->altscreen;
    im->id = imgid;
    if (t->images->len >= MT_IMAGE_MAX) g_ptr_array_remove_index(t->images, 0);
    g_ptr_array_add(t->images, im);
    if (t->widget) term_redraw(t);
}

static void term_clear_images(MtTerm *t) {
    if (!t) return;
    gboolean changed = FALSE;
    if (t->images && t->images->len) {
        g_ptr_array_set_size(t->images, 0);
        changed = TRUE;
    }
    if (t->trail_len) {
        t->trail_len = 0;
        changed = TRUE;
    }
    if (changed && t->widget) term_redraw(t);
}

/* Feed data to libvterm, splitting right after each CSI J (erase display) so
 * kitty images on the erased screen are dropped in sync with the text grid.
 * Without this, a dying TUI that clears with ESC J leaves the fastfetch logo
 * painted over shell output. */
static void vterm_write_segment(MtTerm *t, const char *data, size_t len) {
    if (!t || !t->vt || len == 0) return;
    size_t start = 0;
    size_t i = 0;
    while (i < len) {
        if ((unsigned char)data[i] != 0x1b || i + 1 >= len || data[i + 1] != '[') {
            i++;
            continue;
        }
        size_t j = i + 2;
        while (j < len && (unsigned char)data[j] >= 0x30 && (unsigned char)data[j] <= 0x3f) j++;
        while (j < len && (unsigned char)data[j] >= 0x20 && (unsigned char)data[j] <= 0x2f) j++;
        if (j >= len) break; /* incomplete CSI spans the next write */
        if (data[j] == 'J') {
            int mode = 0;
            size_t k = i + 2;
            if (k < j && data[k] == '?') k++;
            if (k < j && (unsigned char)data[k] >= '0' && (unsigned char)data[k] <= '9') {
                mode = 0;
                while (k < j && (unsigned char)data[k] >= '0' && (unsigned char)data[k] <= '9') {
                    mode = mode * 10 + (data[k] - '0');
                    k++;
                }
            }
            vterm_input_write(t->vt, data + start, j - start + 1);
            start = j + 1;
            if (t->images && t->images->len) term_clear_images_screen(t, mode);
            i = j + 1;
        } else {
            i = j + 1;
        }
    }
    if (start < len) vterm_input_write(t->vt, data + start, len - start);
}

/* Feed PTY bytes to libvterm while intercepting kitty graphics APC sequences. */
static void term_feed_input(MtTerm *t, const char *data, size_t len) {
    if (!t || !t->vt || len == 0) return;
    if (!t->inbuf) {
        if (!memchr(data, 0x1b, len)) {
            vterm_write_segment(t, data, len);
            return;
        }
        t->inbuf = g_byte_array_new();
    }
    g_byte_array_append(t->inbuf, (const guint8 *)data, (guint)len);

    guint8 *buf = t->inbuf->data;
    size_t total = t->inbuf->len;
    size_t i = 0;
    for (;;) {
        size_t scan = i;
        size_t apc = (size_t)-1;
        while (scan + 2 < total) {
            guint8 *esc = memchr(buf + scan, 0x1b, total - scan - 2);
            if (!esc) break;
            size_t p = (size_t)(esc - buf);
            if (buf[p + 1] == '_' && buf[p + 2] == 'G') {
                apc = p;
                break;
            }
            scan = p + 1;
        }
        if (apc == (size_t)-1) {
            size_t keep = 0;
            if (total >= 2 && buf[total - 2] == 0x1b && buf[total - 1] == '_') keep = 2;
            else if (total >= 1 && buf[total - 1] == 0x1b) keep = 1;
            if (total > i + keep) vterm_write_segment(t, (const char *)buf + i, total - i - keep);
            i = total - keep;
            break;
        }
        if (apc > i) vterm_write_segment(t, (const char *)buf + i, apc - i);
        size_t end = (size_t)-1;
        for (size_t j = apc + 3; j + 1 < total; j++) {
            if (buf[j] == 0x1b && buf[j + 1] == '\\') {
                end = j;
                break;
            }
        }
        if (end == (size_t)-1) {
            if (total - apc > 1024 * 1024) {
                /* Malformed or oversized: let libvterm ignore it as plain data. */
                vterm_write_segment(t, (const char *)buf + apc, total - apc);
                i = total;
            } else {
                i = apc;
            }
            break;
        }
        kitty_graphics_apc(t, (const char *)buf + apc + 3, end - (apc + 3));
        i = end + 2;
    }
    if (i > 0) {
        size_t remain = total - i;
        if (remain) memmove(buf, buf + i, remain);
        g_byte_array_set_size(t->inbuf, (guint)remain);
    }
}

static gboolean io_in_cb(GIOChannel *ch, GIOCondition cond, gpointer data) {
    (void)ch;
    MtTerm *t = data;
    if (t->dead || t->pty_fd < 0) {
        t->io_watch = 0;
        return G_SOURCE_REMOVE;
    }
    if (cond & (G_IO_IN | G_IO_HUP | G_IO_ERR)) {
        char buf[65536];
        gboolean eof = FALSE;
        gboolean activity = FALSE;
        for (;;) {
            ssize_t n = read(t->pty_fd, buf, sizeof buf);
            if (n > 0) {
                /* Restore the main screen before the shell's post-crash
                 * message and prompt are parsed, so they land below it. */
                term_sync_modes(t);
                term_feed_input(t, buf, (size_t)n);
                activity = TRUE;
                if (n < (ssize_t)sizeof buf) {
                    /* try once more, pty often has more */
                }
            } else if (n == 0) {
                eof = TRUE;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                eof = TRUE;
                break;
            }
        }
        vterm_screen_flush_damage(t->screen);
        if (t->widget) term_redraw(t);
        if (activity && t->cb.on_activity) t->cb.on_activity(t, t->cb.user_data);
        if (eof) {
            t->io_watch = 0;
            return G_SOURCE_REMOVE;
        }
    }
    return G_SOURCE_CONTINUE;
}

/* Give the shell a clean slate once the job that changed terminal modes is
 * gone: no hidden cursor, no app mouse reporting, no leftover alt screen. */
static void term_reset_modes(MtTerm *t) {
    if (!t) return;
    gboolean changed = FALSE;
    if (t->mouse_mode != VTERM_PROP_MOUSE_NONE) {
        t->mouse_mode = VTERM_PROP_MOUSE_NONE;
        changed = TRUE;
    }
    t->mode_pgid = 0;
    if (!t->cursor_visible) {
        t->cursor_visible = TRUE;
        changed = TRUE;
    }
    if (!t->blink_on) {
        t->blink_on = TRUE;
        changed = TRUE;
    }
    if (t->altscreen && t->vt) {
        /* The app died on the alternate screen: restore the screen it hid. */
        vterm_input_write(t->vt, "\x1b[?1049l", 8);
        vterm_screen_flush_damage(t->screen);
        changed = TRUE;
    }
    if (changed && t->widget) term_redraw(t);
}

static gboolean shell_has_children(pid_t shell_pid) {
    DIR *d = opendir("/proc");
    if (!d) return TRUE; /* cannot tell: assume alive, never reset blindly */
    gboolean found = FALSE;
    struct dirent *ent;
    while (!found && (ent = readdir(d))) {
        if (ent->d_name[0] < '1' || ent->d_name[0] > '9') continue;
        char path[300], buf[512];
        snprintf(path, sizeof path, "/proc/%.32s/stat", ent->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = 0;
        /* stat: pid (comm) state ppid ... ; comm may contain spaces/parens */
        char *rp = strrchr(buf, ')');
        if (!rp || rp[1] != ' ') continue;
        char state = rp[2];
        if (state == 'Z') continue; /* zombies are already dead */
        long ppid = strtol(rp + 4, NULL, 10);
        if (ppid == (long)shell_pid) { found = TRUE; break; }
    }
    closedir(d);
    return found;
}

/* Guard for apps killed mid-run (pkill a TUI): the escape sequences that
 * would have restored mouse reporting never arrive. Runs before feeding PTY
 * output and on user input (no timers, zero idle cost). Checking before PTY
 * output restores the main screen first, so the shell's job message and next
 * prompt appear serially below it instead of being wiped after the fact. */
static void term_sync_modes(MtTerm *t) {
    if (!t || t->dead || t->pty_fd < 0 || t->mode_pgid <= 0) return;
    if (t->mouse_mode == VTERM_PROP_MOUSE_NONE && !t->altscreen && t->cursor_visible) {
        t->mode_pgid = 0;
        return;
    }
    gboolean alive;
    if (t->mode_pgid == (int)t->pid) {
        /* Shell without job control shares one group: look for any child. */
        alive = shell_has_children(t->pid);
    } else {
        /* Job control gave the app its own process group. Checking that group
         * (not all shell children) ignores unrelated background jobs. */
        alive = !(kill(-t->mode_pgid, 0) != 0 && errno == ESRCH);
    }
    if (alive) return;
    term_reset_modes(t);
}

static void child_watch_cb(GPid pid, gint status, gpointer data) {
    MtTerm *t = data;
    t->child_watch = 0;
    g_spawn_close_pid(pid);
    t->pid = 0;
    t->child_exited = TRUE;
    t->exit_status = status;
    term_reset_modes(t);
    if (t->cb.on_exit) t->cb.on_exit(t, t->cb.user_data);
}

/* ---------- spawn ---------- */

static void spawn_child(MtTerm *t, const char *cwd, char **argv) {
    int master = -1;
    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    ws.ws_row = (unsigned short)t->rows;
    ws.ws_col = (unsigned short)t->cols;
    pid_t pid = forkpty(&master, NULL, NULL, &ws);
    if (pid < 0) {
        g_warning("atlas-terminal: forkpty failed: %s", strerror(errno));
        return;
    }
    if (pid == 0) {
        /* child */
        if (cwd && *cwd) {
            if (chdir(cwd) != 0) chdir(g_get_home_dir());
        }
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        setenv("TERM_PROGRAM", "atlas-terminal", 1);
        setenv("TERM_PROGRAM_VERSION", "0.1.0", 1);
        /* Make user-installed tools (e.g. atfind) findable like in a normal terminal. */
        const char *home = g_getenv("HOME");
        if (home && *home) {
            char *local_bin = g_build_filename(home, ".local", "bin", NULL);
            const char *old_path = g_getenv("PATH");
            if (old_path && *old_path) {
                const char *p = old_path;
                gboolean found = FALSE;
                size_t llen = strlen(local_bin);
                while (*p) {
                    const char *colon = strchr(p, ':');
                    size_t len = colon ? (size_t)(colon - p) : strlen(p);
                    if (len == llen && !strncmp(p, local_bin, llen)) { found = TRUE; break; }
                    if (!colon) break;
                    p = colon + 1;
                }
                if (!found) {
                    char *new_path = g_strdup_printf("%s:%s", local_bin, old_path);
                    setenv("PATH", new_path, 1);
                    g_free(new_path);
                }
            } else {
                setenv("PATH", local_bin, 1);
            }
            g_free(local_bin);
        }
        unsetenv("LINES");
        unsetenv("COLUMNS");
        long maxfd = sysconf(_SC_OPEN_MAX);
        if (maxfd < 0 || maxfd > 1024) maxfd = 1024;
        for (int fd = 3; fd < maxfd; fd++) close(fd);
        if (argv && argv[0]) {
            execvp(argv[0], argv);
            _exit(127);
        }
        const char *shell = t->cfg->shell && *t->cfg->shell ? t->cfg->shell : "/bin/bash";
        const char *base = strrchr(shell, '/');
        base = base ? base + 1 : shell;
        char *arg0 = g_strconcat("-", base, NULL);
        char *args[] = { arg0, NULL };
        execvp(shell, args);
        _exit(127);
    }
    t->pty_fd = master;
    t->pid = pid;
    int flags = fcntl(master, F_GETFL, 0);
    if (flags >= 0) fcntl(master, F_SETFL, flags | O_NONBLOCK);
    t->io = g_io_channel_unix_new(master);
    g_io_channel_set_encoding(t->io, NULL, NULL);
    g_io_channel_set_buffered(t->io, FALSE);
    g_io_channel_set_close_on_unref(t->io, FALSE);
    t->io_watch = g_io_add_watch(t->io, G_IO_IN | G_IO_HUP | G_IO_ERR, io_in_cb, t);
    t->child_watch = g_child_watch_add(pid, child_watch_cb, t);
}

/* ---------- colors & metrics ---------- */

static guint32 index_color(const MtTheme *theme, int idx) {
    if (idx < 0) idx = 0;
    if (idx < 16) return theme->palette[idx];
    if (idx < 232) {
        static const int levels[6] = { 0, 95, 135, 175, 215, 255 };
        int n = idx - 16;
        int r = levels[n / 36];
        int g = levels[(n / 6) % 6];
        int b = levels[n % 6];
        return ((guint32)r << 16) | ((guint32)g << 8) | (guint32)b;
    }
    int v = 8 + (idx - 232) * 10;
    if (v > 255) v = 255;
    return ((guint32)v << 16) | ((guint32)v << 8) | (guint32)v;
}

static guint32 resolve_color(MtTerm *t, const VTermColor *col, gboolean is_fg) {
    if (col->type & VTERM_COLOR_DEFAULT_FG) return t->theme.fg;
    if (col->type & VTERM_COLOR_DEFAULT_BG) return t->theme.bg;
    if (VTERM_COLOR_IS_INDEXED(col)) return index_color(&t->theme, col->indexed.idx);
    if (VTERM_COLOR_IS_RGB(col)) {
        return ((guint32)col->rgb.red << 16) | ((guint32)col->rgb.green << 8) | (guint32)col->rgb.blue;
    }
    return is_fg ? t->theme.fg : t->theme.bg;
}

static void set_source_hex(cairo_t *cr, guint32 rgb) {
    cairo_set_source_rgb(cr,
        ((rgb >> 16) & 0xff) / 255.0,
        ((rgb >> 8) & 0xff) / 255.0,
        (rgb & 0xff) / 255.0);
}

static void term_update_metrics(MtTerm *t) {
    if (t->font_desc) pango_font_description_free(t->font_desc);
    t->font_desc = pango_font_description_from_string(t->cfg->font_family ? t->cfg->font_family : "monospace");
    pango_font_description_set_size(t->font_desc, (int)lround(t->font_size * PANGO_SCALE));
    PangoContext *ctx = gtk_widget_create_pango_context(t->widget);
    PangoFontMetrics *metrics = pango_context_get_metrics(ctx, t->font_desc, NULL);
    int asc = pango_font_metrics_get_ascent(metrics);
    int desc = pango_font_metrics_get_descent(metrics);
    double digit_w = pango_font_metrics_get_approximate_digit_width(metrics) / (double)PANGO_SCALE;

    PangoLayout *layout = pango_layout_new(ctx);
    pango_layout_set_font_description(layout, t->font_desc);
    pango_layout_set_text(layout, "MMMMMMMMMM", -1);
    int w = 0, h = 0;
    pango_layout_get_pixel_size(layout, &w, &h);
    double cw = w > 0 ? w / 10.0 : digit_w;
    if (cw <= 0.5) cw = 8.0;
    double ch = (asc + desc) / (double)PANGO_SCALE;
    if (ch < 4) ch = t->font_size * 1.4;

    pango_layout_set_text(layout, "M", -1);
    int lb = pango_layout_get_baseline(layout);

    t->cell_w = cw;
    t->cell_h = ceil(ch);
    t->baseline = asc / (double)PANGO_SCALE;
    t->text_y_off = t->baseline - lb / (double)PANGO_SCALE;

    g_object_unref(layout);
    pango_font_metrics_unref(metrics);
    g_object_unref(ctx);
}

static void term_redraw(MtTerm *t) {
    if (t && t->widget && !t->dead) gtk_widget_queue_draw(t->widget);
}

/* Blinking only changes the cursor cell; repaint that small rectangle instead
 * of the whole grid. on_draw() skips rows outside the cairo clip. */
static void term_redraw_cursor(MtTerm *t) {
    if (!t || !t->widget || t->dead || !t->cfg) return;
    if (t->scroll_offset > 0 || t->cursor_row < 0 || t->cursor_row >= t->rows ||
        t->cursor_col < 0 || t->cursor_col >= t->cols) {
        term_redraw(t);
        return;
    }
    double x = t->cfg->padding + t->cursor_col * t->cell_w;
    double y = t->cfg->padding + t->cursor_row * t->cell_h;
    int rx = (int)floor(x) - 2;
    int ry = (int)floor(y) - 2;
    int rw = (int)ceil(t->cell_w) + 4;
    int rh = (int)ceil(t->cell_h) + 4;
    if (rx < 0) rx = 0;
    if (ry < 0) ry = 0;
    gtk_widget_queue_draw_area(t->widget, rx, ry, rw, rh);
}

static void term_resize_grid(MtTerm *t) {
    int w = gtk_widget_get_allocated_width(t->widget);
    int h = gtk_widget_get_allocated_height(t->widget);
    int pad = t->cfg->padding;
    int cols = (int)floor((w - 2 * pad) / t->cell_w);
    int rows = (int)floor((h - 2 * pad) / t->cell_h);
    if (cols < 2) cols = 2;
    if (rows < 1) rows = 1;
    if (cols > 1000) cols = 1000;
    if (rows > 500) rows = 500;
    if (cols == t->cols && rows == t->rows) return;
    t->cols = cols;
    t->rows = rows;
    if (t->rowbuf) g_free(t->rowbuf);
    t->rowbuf = g_new0(VTermScreenCell, cols);
    if (t->sel_active) {
        if (t->sel_c1 >= cols) t->sel_c1 = cols - 1;
        if (t->sel_c2 >= cols) t->sel_c2 = cols - 1;
    }
    if (t->scroll_offset > t->hist.count) t->scroll_offset = t->hist.count;
    if (t->vt) {
        vterm_set_size(t->vt, rows, cols);
        vterm_screen_flush_damage(t->screen);
        if (t->pty_fd >= 0) {
            struct winsize ws;
            memset(&ws, 0, sizeof ws);
            ws.ws_row = (unsigned short)rows;
            ws.ws_col = (unsigned short)cols;
            ws.ws_xpixel = (unsigned short)(cols * t->cell_w);
            ws.ws_ypixel = (unsigned short)(rows * t->cell_h);
            ioctl(t->pty_fd, TIOCSWINSZ, &ws);
            if (t->pid > 0) kill(t->pid, SIGWINCH);
        }
    }
    if (t->search_query && *t->search_query) term_search_recompute(t);
    term_redraw(t);
}

/* ---------- row access / selection ---------- */

static void get_row_cells(MtTerm *t, long combined_row, VTermScreenCell *out) {
    for (int c = 0; c < t->cols; c++) default_cell(&out[c]);
    if (combined_row < 0) return;
    History *h = &t->hist;
    if (combined_row < h->count) {
        HistLine *line = history_at(t, combined_row);
        if (line) {
            int n = MIN(line->cols, t->cols);
            for (int c = 0; c < n; c++) {
                out[c] = line->cells[c];
                if (out[c].chars[0] == 0) {
                    char wkeep = out[c].width;
                    VTermColor fg = out[c].fg, bg = out[c].bg;
                    VTermScreenCellAttrs at = out[c].attrs;
                    default_cell(&out[c]);
                    out[c].width = wkeep ? wkeep : 1;
                    out[c].fg = fg;
                    out[c].bg = bg;
                    out[c].attrs = at;
                }
            }
        }
        return;
    }
    long live_row = combined_row - h->count;
    if (live_row >= 0 && live_row < t->rows) {
        VTermPos pos = { .row = (int)live_row, .col = 0 };
        for (int c = 0; c < t->cols; c++) {
            pos.col = c;
            if (!vterm_screen_get_cell(t->screen, pos, &out[c])) {
                default_cell(&out[c]);
            } else if (out[c].chars[0] == 0) {
                char wkeep = out[c].width;
                VTermColor fg = out[c].fg, bg = out[c].bg;
                VTermScreenCellAttrs at = out[c].attrs;
                default_cell(&out[c]);
                out[c].width = wkeep ? wkeep : 1;
                out[c].fg = fg;
                out[c].bg = bg;
                out[c].attrs = at;
            }
        }
    }
}

static int pos_cmp(long r1, int c1, long r2, int c2) {
    if (r1 != r2) return r1 < r2 ? -1 : 1;
    if (c1 != c2) return c1 < c2 ? -1 : 1;
    return 0;
}

/* Selection keeps the anchor in sel_r1/sel_c1 and the moving end in
 * sel_r2/sel_c2, so dragging backwards and forwards extends from the same
 * origin. Ordering is computed for display and text extraction without
 * mutating the anchor. */
static void selection_bounds(const MtTerm *t, long *r1, int *c1, long *r2, int *c2) {
    *r1 = t->sel_r1; *c1 = t->sel_c1;
    *r2 = t->sel_r2; *c2 = t->sel_c2;
    if (pos_cmp(*r1, *c1, *r2, *c2) > 0) {
        long tr = *r1; int tc = *c1;
        *r1 = *r2; *c1 = *c2;
        *r2 = tr; *c2 = tc;
    }
}

static gboolean cell_selected(MtTerm *t, long row, int col) {
    if (!t->sel_active) return FALSE;
    long r1, r2; int c1, c2;
    selection_bounds(t, &r1, &c1, &r2, &c2);
    if (pos_cmp(row, col, r1, c1) < 0) return FALSE;
    if (pos_cmp(row, col, r2, c2) > 0) return FALSE;
    return TRUE;
}

/* ---------- drawing ---------- */

typedef struct {
    guint32 fg;
    gboolean bold;
    gboolean italic;
    gboolean underline;
    gboolean strike;
} RunStyle;

static gboolean style_equal(const RunStyle *a, const RunStyle *b) {
    return a->fg == b->fg && a->bold == b->bold && a->italic == b->italic &&
           a->underline == b->underline && a->strike == b->strike;
}

static void append_cell_text(GString *s, const VTermScreenCell *cell) {
    if (cell->chars[0] == 0) {
        g_string_append_c(s, ' ');
        return;
    }
    for (int i = 0; i < VTERM_MAX_CHARS_PER_CELL && cell->chars[i]; i++) {
        char buf[8];
        int n = g_unichar_to_utf8(cell->chars[i], buf);
        if (n > 0) g_string_append_len(s, buf, n);
    }
}

static gboolean run_has_visible_text(const char *text) {
    for (const char *p = text; *p; p++) {
        if (*p != ' ') return TRUE;
    }
    return FALSE;
}

static void flush_text_run(MtTerm *t, cairo_t *cr, PangoLayout *layout, GString *text,
                           const RunStyle *style, int start_col, double y) {
    if (text->len == 0) return;
    if (!run_has_visible_text(text->str)) {
        g_string_truncate(text, 0);
        return;
    }
    pango_layout_set_font_description(layout, t->font_desc);
    pango_layout_set_text(layout, text->str, (int)text->len);
    PangoAttrList *attrs = pango_attr_list_new();
    PangoAttribute *a = pango_attr_foreground_new(
        (guint16)(((style->fg >> 16) & 0xff) * 257),
        (guint16)(((style->fg >> 8) & 0xff) * 257),
        (guint16)((style->fg & 0xff) * 257));
    pango_attr_list_insert(attrs, a);
    if (style->bold) pango_attr_list_insert(attrs, pango_attr_weight_new(PANGO_WEIGHT_BOLD));
    if (style->italic) pango_attr_list_insert(attrs, pango_attr_style_new(PANGO_STYLE_ITALIC));
    if (style->underline) pango_attr_list_insert(attrs, pango_attr_underline_new(PANGO_UNDERLINE_SINGLE));
    if (style->strike) pango_attr_list_insert(attrs, pango_attr_strikethrough_new(TRUE));
    pango_layout_set_attributes(layout, attrs);
    pango_attr_list_unref(attrs);
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    double x = t->cfg->padding + start_col * t->cell_w;
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    g_string_truncate(text, 0);
}

static void draw_row(MtTerm *t, cairo_t *cr, PangoLayout *layout, long combined_row, int screen_row) {
    get_row_cells(t, combined_row, t->rowbuf);
    VTermScreenCell *cells = t->rowbuf;
    double pad = t->cfg->padding;
    double y_top = pad + screen_row * t->cell_h;

    /* backgrounds */
    int run_start = -1, run_end = -1;
    guint32 run_bg = 0;
    for (int c = 0; c < t->cols; c++) {
        const VTermScreenCell *cell = &cells[c];
        if (cell->width == 0) continue;
        int w = cell->width > 1 ? 2 : 1;
        gboolean selected = cell_selected(t, combined_row, c);
        guint32 fg = resolve_color(t, &cell->fg, TRUE);
        guint32 bg = resolve_color(t, &cell->bg, FALSE);
        if (cell->attrs.reverse) {
            guint32 tmp = fg; fg = bg; bg = tmp;
        }
        if (selected) {
            fg = t->theme.selection_fg;
            bg = t->theme.selection_bg;
        }
        if (cell->attrs.conceal) fg = bg;
        (void)fg;
        gboolean draw_bg = (bg != t->theme.bg) || selected;
        int c_end = c + w;
        if (draw_bg) {
            if (run_start >= 0 && bg == run_bg && run_end == c) {
                run_end = c_end;
            } else {
                if (run_start >= 0) {
                    double x0 = pad + run_start * t->cell_w;
                    double x1 = pad + run_end * t->cell_w;
                    set_source_hex(cr, run_bg);
                    cairo_rectangle(cr, floor(x0), floor(y_top), ceil(x1) - floor(x0), ceil(t->cell_h));
                    cairo_fill(cr);
                }
                run_start = c;
                run_end = c_end;
                run_bg = bg;
            }
        } else if (run_start >= 0) {
            double x0 = pad + run_start * t->cell_w;
            double x1 = pad + run_end * t->cell_w;
            set_source_hex(cr, run_bg);
            cairo_rectangle(cr, floor(x0), floor(y_top), ceil(x1) - floor(x0), ceil(t->cell_h));
            cairo_fill(cr);
            run_start = -1;
        }
        if (w > 1) c++;
    }
    if (run_start >= 0) {
        double x0 = pad + run_start * t->cell_w;
        double x1 = pad + run_end * t->cell_w;
        set_source_hex(cr, run_bg);
        cairo_rectangle(cr, floor(x0), floor(y_top), ceil(x1) - floor(x0), ceil(t->cell_h));
        cairo_fill(cr);
    }

    /* text runs */
    GString *run = g_string_new(NULL);
    RunStyle cur;
    memset(&cur, 0, sizeof cur);
    gboolean have_run = FALSE;
    int run_start_col = 0;
    double y_text = y_top + t->text_y_off;

    for (int c = 0; c < t->cols; c++) {
        const VTermScreenCell *cell = &cells[c];
        if (cell->width == 0) continue;
        gboolean selected = cell_selected(t, combined_row, c);
        guint32 fg = resolve_color(t, &cell->fg, TRUE);
        guint32 bg = resolve_color(t, &cell->bg, FALSE);
        if (cell->attrs.reverse) {
            guint32 tmp = fg; fg = bg; bg = tmp;
        }
        if (selected) fg = t->theme.selection_fg;
        if (cell->attrs.conceal) fg = bg;
        RunStyle st;
        st.fg = fg;
        st.bold = cell->attrs.bold != 0;
        st.italic = cell->attrs.italic != 0;
        st.underline = cell->attrs.underline != 0;
        st.strike = cell->attrs.strike != 0;
        if (!have_run) {
            cur = st;
            have_run = TRUE;
            run_start_col = c;
        } else if (!style_equal(&cur, &st)) {
            flush_text_run(t, cr, layout, run, &cur, run_start_col, y_text);
            cur = st;
            run_start_col = c;
        }
        append_cell_text(run, cell);
        if (cell->width > 1) c += cell->width - 1;
    }
    if (have_run) {
        flush_text_run(t, cr, layout, run, &cur, run_start_col, y_text);
    }
    g_string_free(run, TRUE);
}

static void draw_trail(MtTerm *t, cairo_t *cr) {
    if (!t || t->trail_len <= 0 || t->scroll_offset > 0 || !t->cfg || !t->cfg->cursor_trail) return;
    gint64 now = g_get_monotonic_time();
    double pad = t->cfg->padding;
    int shape = t->cursor_shape;
    for (int i = 0; i < t->trail_len; i++) {
        const MtTrailPoint *p = &t->trail[i];
        if (p->row == t->cursor_row && p->col == t->cursor_col) continue;
        double age = (double)(now - p->born_us) / G_USEC_PER_SEC;
        if (age < 0.0 || age >= MT_TRAIL_DECAY) continue;
        double k = 1.0 - age / MT_TRAIL_DECAY;
        double alpha = 0.42 * k * k;
        double x = pad + p->col * t->cell_w;
        double y = pad + p->row * t->cell_h;
        double r = ((t->theme.cursor >> 16) & 0xff) / 255.0;
        double g = ((t->theme.cursor >> 8) & 0xff) / 255.0;
        double b = (t->theme.cursor & 0xff) / 255.0;
        cairo_set_source_rgba(cr, r, g, b, alpha);
        if (shape == 1) {
            /* Bar cursor: fading vertical hairline, thinner than the cursor. */
            double w = 1.0 + 1.0 * k;
            cairo_rectangle(cr, floor(x), floor(y + 1.0), w, ceil(t->cell_h) - 2.0);
        } else {
            /* Block/underline cursor: fading underline, never a fake block cursor. */
            double h = 1.0 + 1.5 * k;
            cairo_rectangle(cr, floor(x), floor(y + t->cell_h - h), ceil(t->cell_w), h);
        }
        cairo_fill(cr);
    }
    cairo_set_source_rgb(cr, 0, 0, 0);
}

static void term_trail_push(MtTerm *t, int row, int col) {
    if (!t || !t->cfg || !t->cfg->cursor_trail) return;
    gint64 now = g_get_monotonic_time();
    if (t->trail_len > 0) {
        MtTrailPoint *last = &t->trail[t->trail_len - 1];
        if (last->row == row && last->col == col) return;
        double age = (double)(now - last->born_us) / G_USEC_PER_SEC;
        if (age >= MT_TRAIL_DECAY) t->trail_len = 0;
    }
    if (t->trail_len >= MT_TRAIL_MAX) {
        memmove(t->trail, t->trail + 1, sizeof(t->trail[0]) * (MT_TRAIL_MAX - 1));
        t->trail_len = MT_TRAIL_MAX - 1;
    }
    t->trail[t->trail_len].row = row;
    t->trail[t->trail_len].col = col;
    t->trail[t->trail_len].born_us = now;
    t->trail_len++;
    if (!t->trail_timer) t->trail_timer = g_timeout_add(MT_TRAIL_FRAME_MS, term_trail_tick, t);
}

static gboolean term_trail_tick(gpointer data) {
    MtTerm *t = data;
    if (!t || t->dead) { if (t) t->trail_timer = 0; return G_SOURCE_REMOVE; }
    gint64 now = g_get_monotonic_time();
    int keep = 0;
    for (int i = 0; i < t->trail_len; i++) {
        double age = (double)(now - t->trail[i].born_us) / G_USEC_PER_SEC;
        if (age < MT_TRAIL_DECAY) t->trail[keep++] = t->trail[i];
    }
    t->trail_len = keep;
    term_redraw(t);
    if (keep == 0) {
        t->trail_timer = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void draw_cursor(MtTerm *t, cairo_t *cr) {
    if (t->scroll_offset > 0) return;
    if (!t->cursor_visible) return;
    if (t->cursor_row < 0 || t->cursor_row >= t->rows) return;
    if (t->cursor_col < 0 || t->cursor_col >= t->cols) return;
    if (t->focused && t->blink_enabled && !t->blink_on) return;
    double pad = t->cfg->padding;
    double x = pad + t->cursor_col * t->cell_w;
    double y = pad + t->cursor_row * t->cell_h;
    int shape = t->cursor_shape;
    if (shape == 0) {
        cairo_save(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_DIFFERENCE);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_rectangle(cr, floor(x), floor(y), ceil(t->cell_w), ceil(t->cell_h));
        cairo_fill(cr);
        cairo_restore(cr);
    } else if (shape == 1) {
        set_source_hex(cr, t->theme.cursor);
        double w = 2.0;
        cairo_rectangle(cr, floor(x), floor(y), w, ceil(t->cell_h));
        cairo_fill(cr);
    } else {
        set_source_hex(cr, t->theme.cursor);
        double h = 2.0;
        cairo_rectangle(cr, floor(x), floor(y + t->cell_h - h), ceil(t->cell_w), h);
        cairo_fill(cr);
    }
    (void)cr;
}

static gboolean on_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)widget;
    MtTerm *t = data;
    /* Content stays opaque; only the header/tab chrome turns translucent. */
    cairo_set_source_rgb(cr,
        ((t->theme.bg >> 16) & 0xff) / 255.0,
        ((t->theme.bg >> 8) & 0xff) / 255.0,
        (t->theme.bg & 0xff) / 255.0);
    cairo_paint(cr);
    draw_images(t, cr);
    if (!t->font_desc) return TRUE;
    draw_trail(t, cr);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(layout, t->font_desc);
    long top = (long)t->hist.count - t->scroll_offset;
    double clip_x1, clip_y1, clip_x2, clip_y2;
    cairo_clip_extents(cr, &clip_x1, &clip_y1, &clip_x2, &clip_y2);
    double pad_top = t->cfg ? t->cfg->padding : 0.0;
    for (int r = 0; r < t->rows; r++) {
        double row_top = pad_top + r * t->cell_h;
        if (row_top + t->cell_h < clip_y1 || row_top > clip_y2) continue;
        draw_row(t, cr, layout, top + r, r);
    }
    g_object_unref(layout);
    draw_cursor(t, cr);
    if (t->flash_active) {
        set_source_hex(cr, t->theme.cursor);
        double lw = 3.0;
        double w = gtk_widget_get_allocated_width(widget);
        double h = gtk_widget_get_allocated_height(widget);
        cairo_set_line_width(cr, lw);
        cairo_rectangle(cr, lw / 2, lw / 2, w - lw, h - lw);
        cairo_stroke(cr);
    }
    return TRUE;
}

/* ---------- selection actions ---------- */

static char *term_get_selection_text(MtTerm *t) {
    if (!t->sel_active) return NULL;
    long r1, r2; int c1, c2;
    selection_bounds(t, &r1, &c1, &r2, &c2);
    GString *out = g_string_new(NULL);
    for (long row = r1; row <= r2; row++) {
        get_row_cells(t, row, t->rowbuf);
        GString *line = g_string_new(NULL);
        int cstart = (row == r1) ? c1 : 0;
        int cend = (row == r2) ? c2 : t->cols - 1;
        for (int c = cstart; c <= cend && c < t->cols; c++) {
            const VTermScreenCell *cell = &t->rowbuf[c];
            if (cell->width == 0) continue;
            append_cell_text(line, cell);
            if (cell->width > 1) c += cell->width - 1;
        }
        while (line->len > 0 && line->str[line->len - 1] == ' ') g_string_truncate(line, line->len - 1);
        g_string_append_len(out, line->str, line->len);
        if (row < r2) g_string_append_c(out, '\n');
        g_string_free(line, TRUE);
    }
    return g_string_free(out, FALSE);
}

void mt_term_copy(MtTerm *t) {
    if (!t || t->dead) return;
    char *text = term_get_selection_text(t);
    if (text && *text) {
        GtkClipboard *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
        if (cb) gtk_clipboard_set_text(cb, text, -1);
        /* Also publish to PRIMARY so middle-click paste matches X11 habits. */
        GtkClipboard *primary = gtk_clipboard_get(GDK_SELECTION_PRIMARY);
        if (primary) gtk_clipboard_set_text(primary, text, -1);
    }
    g_free(text);
}

/* Auto-copy after any selection gesture (drag, double-click, triple-click,
 * select-all). Fails quietly when nothing is selected. */
static void selection_copy_if_enabled(MtTerm *t) {
    if (!t || t->dead || !t->cfg || !t->cfg->copy_on_select || !t->sel_active) return;
    char *text = term_get_selection_text(t);
    gboolean has = text && *text;
    g_free(text);
    if (!has) return;
    mt_term_copy(t);
    if (t->cb.on_copy) t->cb.on_copy(t, t->cb.user_data);
}

static void paste_text_into_term(MtTerm *t, const char *text) {
    if (!t || t->dead || !text || !*text) return;
    if (t->scroll_offset > 0) {
        t->scroll_offset = 0;
        term_redraw(t);
    }
    vterm_keyboard_start_paste(t->vt);
    const char *p = text;
    while (*p) {
        gunichar c = g_utf8_get_char_validated(p, -1);
        if (c == (gunichar)-1 || c == (gunichar)-2) {
            p++;
            continue;
        }
        if (c == '\r') c = '\n';
        vterm_keyboard_unichar(t->vt, (uint32_t)c, VTERM_MOD_NONE);
        p = g_utf8_next_char(p);
    }
    vterm_keyboard_end_paste(t->vt);
    vterm_screen_flush_damage(t->screen);
    term_redraw(t);
}

static void clipboard_text_cb(GtkClipboard *clipboard, const char *text, gpointer data) {
    (void)clipboard;
    GtkWidget *widget = data;
    MtTerm *t = g_object_get_data(G_OBJECT(widget), "mt-term");
    if (t && !t->dead) paste_text_into_term(t, text);
    g_object_unref(widget);
}

void mt_term_paste(MtTerm *t) {
    if (!t || t->dead) return;
    GtkClipboard *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    gtk_clipboard_request_text(cb, clipboard_text_cb, g_object_ref(t->widget));
}

static void paste_primary_cb(GtkClipboard *clipboard, const char *text, gpointer data) {
    (void)clipboard;
    GtkWidget *widget = data;
    MtTerm *t = g_object_get_data(G_OBJECT(widget), "mt-term");
    if (t && !t->dead) paste_text_into_term(t, text);
    g_object_unref(widget);
}

void mt_term_select_all(MtTerm *t) {
    if (!t || t->dead) return;
    t->sel_active = TRUE;
    t->sel_dragging = FALSE;
    t->sel_r1 = 0;
    t->sel_c1 = 0;
    t->sel_r2 = (long)t->hist.count + t->rows - 1;
    t->sel_c2 = t->cols - 1;
    term_redraw(t);
    selection_copy_if_enabled(t);
}

void mt_term_clear_scrollback(MtTerm *t) {
    if (!t || t->dead) return;
    history_clear(t);
    if (t->search_query && *t->search_query) term_search_recompute(t);
    term_redraw(t);
}

void mt_term_reset(MtTerm *t) {
    if (!t || t->dead) return;
    term_clear_images(t);
    vterm_screen_reset(t->screen, 1);
    term_redraw(t);
}

/* ---------- search ---------- */

static void match_free(gpointer p) { g_free(p); }

static void term_search_recompute(MtTerm *t) {
    if (t->matches) {
        g_ptr_array_unref(t->matches);
        t->matches = NULL;
    }
    t->match_index = -1;
    if (!t->search_query || !*t->search_query) {
        term_redraw(t);
        return;
    }
    t->matches = g_ptr_array_new_with_free_func(match_free);
    char *q = g_ascii_strdown(t->search_query, -1);
    size_t qlen = strlen(q);
    if (qlen == 0) {
        g_free(q);
        return;
    }
    GString *line = g_string_new(NULL);
    GArray *map = g_array_new(FALSE, FALSE, sizeof(gint));
    long total = (long)t->hist.count + t->rows;
    for (long row = 0; row < total; row++) {
        get_row_cells(t, row, t->rowbuf);
        g_string_truncate(line, 0);
        g_array_set_size(map, 0);
        for (int c = 0; c < t->cols; c++) {
            const VTermScreenCell *cell = &t->rowbuf[c];
            if (cell->width == 0) continue;
            int start = (int)line->len;
            append_cell_text(line, cell);
            int end = (int)line->len;
            for (int b = start; b < end; b++) {
                gint cv = c;
                g_array_append_val(map, cv);
            }
            if (cell->width > 1) c += cell->width - 1;
        }
        if (line->len == 0) continue;
        char *low = g_ascii_strdown(line->str, (gssize)line->len);
        char *p = low;
        while ((p = strstr(p, q)) != NULL) {
            size_t off = (size_t)(p - low);
            if (off < map->len) {
                MtMatch *m = g_new0(MtMatch, 1);
                m->row = row;
                m->start_col = g_array_index(map, gint, off);
                size_t endoff = off + qlen - 1;
                if (endoff >= map->len) endoff = map->len - 1;
                m->end_col = g_array_index(map, gint, endoff);
                if (m->end_col < m->start_col) m->end_col = m->start_col;
                g_ptr_array_add(t->matches, m);
            }
            p += qlen;
        }
        g_free(low);
    }
    g_free(q);
    g_string_free(line, TRUE);
    g_array_free(map, TRUE);
    t->match_index = -1;
    term_redraw(t);
}

int mt_term_search_count(MtTerm *t) {
    if (!t || !t->matches) return 0;
    return (int)t->matches->len;
}

int mt_term_search_index(MtTerm *t) {
    if (!t || !t->matches || t->match_index < 0) return -1;
    return t->match_index;
}

void mt_term_search_clear(MtTerm *t) {
    if (!t || t->dead) return;
    g_free(t->search_query);
    t->search_query = NULL;
    if (t->matches) {
        g_ptr_array_unref(t->matches);
        t->matches = NULL;
    }
    t->match_index = -1;
    if (t->sel_active) {
        t->sel_active = FALSE;
        t->sel_dragging = FALSE;
    }
    term_redraw(t);
}

gboolean mt_term_search_step(MtTerm *t, gboolean forward) {
    if (!t || !t->matches || t->matches->len == 0) return FALSE;
    int n = (int)t->matches->len;
    if (t->match_index < 0) t->match_index = forward ? 0 : n - 1;
    else t->match_index = (t->match_index + (forward ? 1 : -1) + n) % n;
    MtMatch *m = g_ptr_array_index(t->matches, t->match_index);
    t->sel_active = TRUE;
    t->sel_dragging = FALSE;
    t->sel_r1 = t->sel_r2 = m->row;
    t->sel_c1 = m->start_col;
    t->sel_c2 = m->end_col;
    long top = (long)t->hist.count - t->scroll_offset;
    if (m->row < top || m->row >= top + t->rows) {
        if (m->row >= t->hist.count) {
            t->scroll_offset = 0;
        } else {
            long new_top = m->row - t->rows / 2;
            if (new_top < 0) new_top = 0;
            if (new_top > t->hist.count) new_top = t->hist.count;
            t->scroll_offset = (int)(t->hist.count - new_top);
        }
    }
    if (t->scroll_offset > t->hist.count) t->scroll_offset = t->hist.count;
    if (t->scroll_offset < 0) t->scroll_offset = 0;
    term_redraw(t);
    return TRUE;
}

gboolean mt_term_search_set(MtTerm *t, const char *query) {
    if (!t || t->dead) return FALSE;
    const char *q = query ? query : "";
    if (t->search_query && g_strcmp0(t->search_query, q) == 0) {
        int n = mt_term_search_count(t);
        return n > 0;
    }
    g_free(t->search_query);
    t->search_query = g_strdup(q);
    term_search_recompute(t);
    if (t->matches && t->matches->len > 0) {
        t->match_index = -1;
        mt_term_search_step(t, TRUE);
        return TRUE;
    }
    if (t->sel_active) {
        t->sel_active = FALSE;
        t->sel_dragging = FALSE;
    }
    term_redraw(t);
    return FALSE;
}

/* ---------- keyboard ---------- */

static void term_scroll_to_offset(MtTerm *t, int offset) {
    if (!t) return;
    if (offset < 0) offset = 0;
    if (offset > t->hist.count) offset = t->hist.count;
    if (offset != t->scroll_offset) {
        t->scroll_offset = offset;
        term_redraw(t);
    }
}

static gboolean is_reserved_shortcut(guint state, guint keyval) {
    gboolean ctrl = (state & GDK_CONTROL_MASK) != 0;
    gboolean shift = (state & GDK_SHIFT_MASK) != 0;
    gboolean alt = (state & GDK_MOD1_MASK) != 0;
    if (keyval == GDK_KEY_F11) return TRUE;
    if (ctrl && shift) {
        guint lk = gdk_keyval_to_lower(keyval);
        if (lk == 't' || lk == 'w' || lk == 'c' || lk == 'v' || lk == 'f' || lk == 'n' ||
            lk == 'q' || lk == 'd' || lk == 'e' || lk == 'k' || lk == 'a' || lk == 'b')
            return TRUE;
        if (keyval == GDK_KEY_Up || keyval == GDK_KEY_Down) return TRUE;
        if (keyval == GDK_KEY_plus || keyval == GDK_KEY_equal || keyval == GDK_KEY_KP_Add ||
            keyval == GDK_KEY_minus || keyval == GDK_KEY_KP_Subtract || keyval == GDK_KEY_0 ||
            keyval == GDK_KEY_parenright || keyval == GDK_KEY_Tab || keyval == GDK_KEY_ISO_Left_Tab ||
            keyval == GDK_KEY_Page_Up || keyval == GDK_KEY_Page_Down)
            return TRUE;
    }
    if (ctrl && !shift) {
        if (keyval == GDK_KEY_Page_Up || keyval == GDK_KEY_Page_Down ||
            keyval == GDK_KEY_Tab || keyval == GDK_KEY_ISO_Left_Tab)
            return TRUE;
    }
    if (alt && !ctrl && !shift) {
        if (keyval >= GDK_KEY_1 && keyval <= GDK_KEY_9) return TRUE;
    }
    return FALSE;
}

static gboolean on_key_press(GtkWidget *widget, GdkEventKey *ev, gpointer data) {
    (void)widget;
    MtTerm *t = data;
    if (!t || t->dead) return FALSE;
    term_sync_modes(t);
    guint state = ev->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_MOD1_MASK);
    guint keyval = ev->keyval;

    if (is_reserved_shortcut(state, keyval)) return FALSE;

    if (!(state & (GDK_CONTROL_MASK | GDK_MOD1_MASK)) && (state & GDK_SHIFT_MASK)) {
        if (keyval == GDK_KEY_Page_Up) { term_scroll_to_offset(t, t->scroll_offset + t->rows - 1); return TRUE; }
        if (keyval == GDK_KEY_Page_Down) { term_scroll_to_offset(t, t->scroll_offset - (t->rows - 1)); return TRUE; }
        if (keyval == GDK_KEY_Home) { term_scroll_to_offset(t, t->hist.count); return TRUE; }
        if (keyval == GDK_KEY_End) { term_scroll_to_offset(t, 0); return TRUE; }
    }

    if (t->scroll_offset > 0) {
        t->scroll_offset = 0;
        term_redraw(t);
    }

    VTermModifier mod = VTERM_MOD_NONE;
    if (state & GDK_SHIFT_MASK) mod |= VTERM_MOD_SHIFT;
    if (state & GDK_CONTROL_MASK) mod |= VTERM_MOD_CTRL;
    if (state & GDK_MOD1_MASK) mod |= VTERM_MOD_ALT;

    VTermKey vk = VTERM_KEY_NONE;
    switch (keyval) {
        case GDK_KEY_Return: case GDK_KEY_KP_Enter: vk = VTERM_KEY_ENTER; break;
        case GDK_KEY_Tab: case GDK_KEY_KP_Tab: case GDK_KEY_ISO_Left_Tab: vk = VTERM_KEY_TAB; break;
        case GDK_KEY_BackSpace: vk = VTERM_KEY_BACKSPACE; break;
        case GDK_KEY_Escape: vk = VTERM_KEY_ESCAPE; break;
        case GDK_KEY_Up: case GDK_KEY_KP_Up: vk = VTERM_KEY_UP; break;
        case GDK_KEY_Down: case GDK_KEY_KP_Down: vk = VTERM_KEY_DOWN; break;
        case GDK_KEY_Left: case GDK_KEY_KP_Left: vk = VTERM_KEY_LEFT; break;
        case GDK_KEY_Right: case GDK_KEY_KP_Right: vk = VTERM_KEY_RIGHT; break;
        case GDK_KEY_Insert: case GDK_KEY_KP_Insert: vk = VTERM_KEY_INS; break;
        case GDK_KEY_Delete: case GDK_KEY_KP_Delete: vk = VTERM_KEY_DEL; break;
        case GDK_KEY_Home: case GDK_KEY_KP_Home: vk = VTERM_KEY_HOME; break;
        case GDK_KEY_End: case GDK_KEY_KP_End: vk = VTERM_KEY_END; break;
        case GDK_KEY_Page_Up: case GDK_KEY_KP_Page_Up: vk = VTERM_KEY_PAGEUP; break;
        case GDK_KEY_Page_Down: case GDK_KEY_KP_Page_Down: vk = VTERM_KEY_PAGEDOWN; break;
        default:
            if (keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F35) vk = VTERM_KEY_FUNCTION((int)(keyval - GDK_KEY_F1 + 1));
            break;
    }
    if (vk != VTERM_KEY_NONE) {
        if (keyval == GDK_KEY_ISO_Left_Tab) mod |= VTERM_MOD_SHIFT;
        if (keyval == GDK_KEY_Tab && (mod & VTERM_MOD_SHIFT)) mod &= ~VTERM_MOD_SHIFT;
        if (!(state & (GDK_CONTROL_MASK | GDK_MOD1_MASK))) {
            switch (keyval) {
                case GDK_KEY_BackSpace: case GDK_KEY_Delete:
                case GDK_KEY_Left: case GDK_KEY_KP_Left:
                case GDK_KEY_Right: case GDK_KEY_KP_Right:
                case GDK_KEY_Up: case GDK_KEY_KP_Up:
                case GDK_KEY_Down: case GDK_KEY_KP_Down:
                case GDK_KEY_Home: case GDK_KEY_KP_Home:
                case GDK_KEY_End: case GDK_KEY_KP_End:
                    term_trail_push(t, t->cursor_row, t->cursor_col);
                    break;
                default:
                    break;
            }
        }
        vterm_keyboard_key(t->vt, vk, mod);
        vterm_screen_flush_damage(t->screen);
        term_redraw(t);
        return TRUE;
    }

    guint32 uc = 0;
    gboolean ctrl = (state & GDK_CONTROL_MASK) != 0;
    gboolean alt = (state & GDK_MOD1_MASK) != 0;
    if (!ctrl && !alt && ev->string && ev->string[0]) {
        gunichar ch = g_utf8_get_char_validated(ev->string, -1);
        if (ch != (gunichar)-1 && ch != (gunichar)-2) uc = (guint32)ch;
    }
    if (uc == 0) {
        guint kv = keyval;
        if (ctrl) kv = gdk_keyval_to_lower(kv);
        gunichar ch = gdk_keyval_to_unicode(kv);
        if (ch) uc = (guint32)ch;
    }
    if (uc == 0) return FALSE;
    VTermModifier umod = mod & (VTERM_MOD_CTRL | VTERM_MOD_ALT);
    if (!ctrl && !alt && uc != 0)
        term_trail_push(t, t->cursor_row, t->cursor_col);
    vterm_keyboard_unichar(t->vt, uc, umod);
    vterm_screen_flush_damage(t->screen);
    term_redraw(t);
    return TRUE;
}

/* ---------- mouse ---------- */

static void widget_to_cell(MtTerm *t, double x, double y, long *row, int *col) {
    double pad = t->cfg->padding;
    int c = (int)floor((x - pad) / t->cell_w);
    int r = (int)floor((y - pad) / t->cell_h);
    if (c < 0) c = 0;
    if (c >= t->cols) c = t->cols - 1;
    if (r < 0) r = 0;
    if (r >= t->rows) r = t->rows - 1;
    long top = (long)t->hist.count - t->scroll_offset;
    long cr = top + r;
    if (cr < 0) cr = 0;
    long maxr = (long)t->hist.count + t->rows - 1;
    if (cr > maxr) cr = maxr;
    *row = cr;
    *col = c;
}

static gboolean run_is_word_char(MtTerm *t, uint32_t ch) {
    if (ch == 0) return FALSE;
    if (ch > 127) return TRUE;
    if (t && t->cfg && t->cfg->word_chars && *t->cfg->word_chars) {
        if (ch < 128 && strchr(t->cfg->word_chars, (int)ch)) return TRUE;
    }
    if (ch == ' ' || ch == '\t') return FALSE;
    if (ch == '"' || ch == '\'' || ch == '(' || ch == ')' || ch == '[' || ch == ']' ||
        ch == '{' || ch == '}' || ch == '<' || ch == '>' || ch == ',' || ch == ';' ||
        ch == '|' || ch == '=' || ch == '+' || ch == '*' || ch == '&' || ch == '!' ||
        ch == '?' || ch == '#')
        return FALSE;
    return TRUE;
}

static void select_word_at(MtTerm *t, long row, int col) {
    get_row_cells(t, row, t->rowbuf);
    if (col < 0 || col >= t->cols) return;
    int c = col;
    while (c > 0) {
        const VTermScreenCell *cell = &t->rowbuf[c - 1];
        if (cell->width == 0) { c--; continue; }
        if (!run_is_word_char(t, cell->chars[0])) break;
        c--;
    }
    int start = c;
    c = col;
    while (c < t->cols) {
        const VTermScreenCell *cell = &t->rowbuf[c];
        if (cell->width == 0) { c++; continue; }
        if (!run_is_word_char(t, cell->chars[0])) break;
        c++;
    }
    int end = c - 1;
    if (end < start) return;
    t->sel_active = TRUE;
    t->sel_dragging = FALSE;
    t->sel_r1 = t->sel_r2 = row;
    t->sel_c1 = start;
    t->sel_c2 = end;
    term_redraw(t);
}

static void context_menu_copy(GtkMenuItem *item, gpointer data) { (void)item; mt_term_copy(data); }
static void context_menu_paste(GtkMenuItem *item, gpointer data) { (void)item; mt_term_paste(data); }
static void context_menu_select_all(GtkMenuItem *item, gpointer data) { (void)item; mt_term_select_all(data); }
static void context_menu_clear(GtkMenuItem *item, gpointer data) { (void)item; mt_term_clear_scrollback(data); }
static void context_menu_reset(GtkMenuItem *item, gpointer data) { (void)item; mt_term_reset(data); }

/* Screen-relative cell (0..rows-1, 0..cols-1) used for mouse reporting.
 * Unlike widget_to_cell this does not add scrollback rows. */
static void widget_to_screen_cell(MtTerm *t, double x, double y, int *row, int *col) {
    double pad = t->cfg->padding;
    int c = (int)floor((x - pad) / t->cell_w);
    int r = (int)floor((y - pad) / t->cell_h);
    if (c < 0) c = 0;
    if (c >= t->cols) c = t->cols - 1;
    if (r < 0) r = 0;
    if (r >= t->rows) r = t->rows - 1;
    *row = r;
    *col = c;
}

static VTermModifier mouse_mod(guint state) {
    VTermModifier mod = VTERM_MOD_NONE;
    if (state & GDK_SHIFT_MASK) mod |= VTERM_MOD_SHIFT;
    if (state & GDK_CONTROL_MASK) mod |= VTERM_MOD_CTRL;
    if (state & GDK_MOD1_MASK) mod |= VTERM_MOD_ALT;
    return mod;
}

/* Applications that enable terminal mouse reporting (DECSET 1000/1002/1003,
 * SGR 1006, etc.) receive mouse events through libvterm. Shift overrides the
 * report so local text selection, paste and the context menu stay reachable. */
static gboolean app_wants_mouse(const MtTerm *t, guint state) {
    return t && t->mouse_mode != VTERM_PROP_MOUSE_NONE &&
           !(state & GDK_SHIFT_MASK);
}

static int vterm_button_from_gdk(guint button) {
    switch (button) {
        case 1: return 1;
        case 2: return 2;
        case 3: return 3;
        case 4: return 4;
        case 5: return 5;
        case 6: return 6;
        case 7: return 7;
        case 8: return 8;
        case 9: return 9;
        default: return 0;
    }
}

static void show_context_menu(MtTerm *t, GtkWidget *widget, GdkEventButton *ev) {
    GtkWidget *menu = gtk_menu_new();
    GtkWidget *item;
    item = gtk_menu_item_new_with_label("Copy");
    gtk_widget_set_sensitive(item, t->sel_active);
    g_signal_connect(item, "activate", G_CALLBACK(context_menu_copy), t);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    item = gtk_menu_item_new_with_label("Paste");
    g_signal_connect(item, "activate", G_CALLBACK(context_menu_paste), t);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    item = gtk_menu_item_new_with_label("Select All");
    g_signal_connect(item, "activate", G_CALLBACK(context_menu_select_all), t);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    item = gtk_menu_item_new_with_label("Clear Scrollback");
    g_signal_connect(item, "activate", G_CALLBACK(context_menu_clear), t);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    item = gtk_menu_item_new_with_label("Reset Terminal");
    g_signal_connect(item, "activate", G_CALLBACK(context_menu_reset), t);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    gtk_widget_show_all(menu);
    g_signal_connect(menu, "deactivate", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_menu_attach_to_widget(GTK_MENU(menu), widget, NULL);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)ev);
}

static gboolean on_button_press(GtkWidget *widget, GdkEventButton *ev, gpointer data) {
    MtTerm *t = data;
    if (!t || t->dead) return FALSE;
    term_sync_modes(t);
    gtk_widget_grab_focus(widget);

    if (app_wants_mouse(t, ev->state)) {
        int btn = vterm_button_from_gdk(ev->button);
        if (!btn) return TRUE;
        int row, col;
        widget_to_screen_cell(t, ev->x, ev->y, &row, &col);
        VTermModifier mod = mouse_mod(ev->state);
        /* Wheel buttons report on press only; libvterm emits release too if asked. */
        vterm_mouse_move(t->vt, row, col, mod);
        vterm_mouse_button(t->vt, btn, TRUE, mod);
        return TRUE;
    }

    if (ev->type == GDK_BUTTON_PRESS && ev->button == 3) {
        show_context_menu(t, widget, ev);
        return TRUE;
    }
    if (ev->button == 2) {
        GtkClipboard *primary = gtk_clipboard_get(GDK_SELECTION_PRIMARY);
        gtk_clipboard_request_text(primary, paste_primary_cb, g_object_ref(widget));
        return TRUE;
    }
    if (ev->button != 1) return TRUE;
    long row; int col;
    widget_to_cell(t, ev->x, ev->y, &row, &col);
    if (ev->type == GDK_2BUTTON_PRESS) {
        select_word_at(t, row, col);
        selection_copy_if_enabled(t);
        return TRUE;
    }
    if (ev->type == GDK_3BUTTON_PRESS) {
        get_row_cells(t, row, t->rowbuf);
        int last = 0;
        for (int c = 0; c < t->cols; c++) {
            if (t->rowbuf[c].width > 0 && t->rowbuf[c].chars[0] != 0 && t->rowbuf[c].chars[0] != ' ') last = c;
        }
        t->sel_active = TRUE;
        t->sel_dragging = FALSE;
        t->sel_r1 = t->sel_r2 = row;
        t->sel_c1 = 0;
        t->sel_c2 = last;
        term_redraw(t);
        selection_copy_if_enabled(t);
        return TRUE;
    }
    if (ev->type != GDK_BUTTON_PRESS) return TRUE;
    if (ev->state & GDK_SHIFT_MASK) {
        /* Extend from the existing anchor; start a new selection if none. */
        if (!t->sel_active) {
            t->sel_r1 = t->sel_r2 = row;
            t->sel_c1 = t->sel_c2 = col;
        } else {
            t->sel_r2 = row;
            t->sel_c2 = col;
        }
        t->sel_active = TRUE;
    } else {
        t->sel_r1 = t->sel_r2 = row;
        t->sel_c1 = t->sel_c2 = col;
        /* Active immediately so the drag highlight is visible while moving. */
        t->sel_active = TRUE;
    }
    t->sel_dragging = TRUE;
    term_redraw(t);
    return TRUE;
}

static gboolean on_button_release(GtkWidget *widget, GdkEventButton *ev, gpointer data) {
    (void)widget;
    MtTerm *t = data;
    if (!t || t->dead) return FALSE;

    if (app_wants_mouse(t, ev->state)) {
        int btn = vterm_button_from_gdk(ev->button);
        /* Wheel buttons report on press only. */
        if (btn < 1 || btn > 3) return TRUE;
        int row, col;
        widget_to_screen_cell(t, ev->x, ev->y, &row, &col);
        VTermModifier mod = mouse_mod(ev->state);
        vterm_mouse_move(t->vt, row, col, mod);
        vterm_mouse_button(t->vt, btn, FALSE, mod);
        return TRUE;
    }

    if (ev->button != 1) return FALSE;
    if (!t->sel_dragging) return TRUE;
    t->sel_dragging = FALSE;
    long row; int col;
    widget_to_cell(t, ev->x, ev->y, &row, &col);
    t->sel_r2 = row;
    t->sel_c2 = col;
    if (t->sel_r1 == t->sel_r2 && t->sel_c1 == t->sel_c2) {
        t->sel_active = FALSE;
    } else {
        t->sel_active = TRUE;
        selection_copy_if_enabled(t);
    }
    /* copy-on-select replaces clipboard but selection stays highlighted */
    term_redraw(t);
    return TRUE;
}

static gboolean on_motion(GtkWidget *widget, GdkEventMotion *ev, gpointer data) {
    (void)widget;
    MtTerm *t = data;
    if (!t || t->dead) return FALSE;
    if (t->sel_dragging) {
        long row; int col;
        widget_to_cell(t, ev->x, ev->y, &row, &col);
        if (row == t->sel_r2 && col == t->sel_c2) return TRUE;
        t->sel_r2 = row;
        t->sel_c2 = col;
        term_redraw(t);
        return TRUE;
    }
    if (app_wants_mouse(t, ev->state)) {
        int row, col;
        widget_to_screen_cell(t, ev->x, ev->y, &row, &col);
        vterm_mouse_move(t->vt, row, col, mouse_mod(ev->state));
        return TRUE;
    }
    return FALSE;
}

static int scroll_button_from_event(GdkEventScroll *ev) {
    if (ev->direction == GDK_SCROLL_UP) return 4;
    if (ev->direction == GDK_SCROLL_DOWN) return 5;
    if (ev->direction == GDK_SCROLL_LEFT) return 6;
    if (ev->direction == GDK_SCROLL_RIGHT) return 7;
    if (ev->direction == GDK_SCROLL_SMOOTH) {
        if (ev->delta_y < 0) return 4;
        if (ev->delta_y > 0) return 5;
        if (ev->delta_x < 0) return 6;
        if (ev->delta_x > 0) return 7;
    }
    return 0;
}

static gboolean on_scroll(GtkWidget *widget, GdkEventScroll *ev, gpointer data) {
    (void)widget;
    MtTerm *t = data;
    if (!t || t->dead) return FALSE;
    term_sync_modes(t);

    if (app_wants_mouse(t, ev->state)) {
        int btn = scroll_button_from_event(ev);
        if (!btn) return TRUE;
        int row, col;
        widget_to_screen_cell(t, ev->x, ev->y, &row, &col);
        VTermModifier mod = mouse_mod(ev->state);
        vterm_mouse_move(t->vt, row, col, mod);
        vterm_mouse_button(t->vt, btn, TRUE, mod);
        return TRUE;
    }

    int lines = t->cfg->scroll_lines > 0 ? t->cfg->scroll_lines : 3;
    int delta = 0;
    if (ev->direction == GDK_SCROLL_UP) delta = lines;
    else if (ev->direction == GDK_SCROLL_DOWN) delta = -lines;
    else if (ev->direction == GDK_SCROLL_SMOOTH) {
        if (ev->delta_y < 0) delta = lines;
        else if (ev->delta_y > 0) delta = -lines;
    }
    if (delta == 0) return TRUE;
    term_scroll_to_offset(t, t->scroll_offset + delta);
    return TRUE;
}

/* ---------- focus / blink / lifecycle ---------- */

static gboolean blink_tick(gpointer data) {
    MtTerm *t = data;
    if (t->dead) return G_SOURCE_REMOVE;
    if (!t->widget || !gtk_widget_get_mapped(t->widget)) {
        t->blink_on = TRUE;
        return G_SOURCE_CONTINUE;
    }
    if (!t->blink_enabled || !t->focused || t->scroll_offset > 0) {
        if (!t->blink_on) {
            t->blink_on = TRUE;
            term_redraw_cursor(t);
        }
        return G_SOURCE_CONTINUE;
    }
    t->blink_on = !t->blink_on;
    term_redraw_cursor(t);
    return G_SOURCE_CONTINUE;
}

static gboolean on_focus_in(GtkWidget *widget, GdkEventFocus *ev, gpointer data) {
    (void)widget; (void)ev;
    MtTerm *t = data;
    t->focused = TRUE;
    t->blink_on = TRUE;
    if (t->cb.on_focus) t->cb.on_focus(t, t->cb.user_data);
    term_redraw(t);
    return FALSE;
}

static gboolean on_focus_out(GtkWidget *widget, GdkEventFocus *ev, gpointer data) {
    (void)widget; (void)ev;
    MtTerm *t = data;
    t->focused = FALSE;
    t->blink_on = TRUE;
    term_redraw(t);
    return FALSE;
}

static void on_size_allocate(GtkWidget *widget, GdkRectangle *alloc, gpointer data) {
    (void)widget; (void)alloc;
    MtTerm *t = data;
    if (t && !t->dead) term_resize_grid(t);
}

static void on_widget_destroy(GtkWidget *widget, gpointer data) {
    (void)widget;
    MtTerm *t = data;
    if (t) {
        t->closing = TRUE;
        t->dead = TRUE;
    }
}

static void reap_child_cb(GPid pid, gint status, gpointer data) {
    (void)status; (void)data;
    g_spawn_close_pid(pid);
}

static void term_free(gpointer data) {
    MtTerm *t = data;
    if (!t) return;
    t->dead = TRUE;
    if (t->blink_timer) {
        g_source_remove(t->blink_timer);
        t->blink_timer = 0;
    }
    if (t->flash_timer) {
        g_source_remove(t->flash_timer);
        t->flash_timer = 0;
    }
    if (t->trail_timer) {
        g_source_remove(t->trail_timer);
        t->trail_timer = 0;
    }
    if (t->io_watch) { g_source_remove(t->io_watch); t->io_watch = 0; }
    if (t->io_out_watch) { g_source_remove(t->io_out_watch); t->io_out_watch = 0; }
    if (t->child_watch) { g_source_remove(t->child_watch); t->child_watch = 0; }
    if (t->io) {
        g_io_channel_unref(t->io);
        t->io = NULL;
    }
    if (t->pty_fd >= 0) {
        close(t->pty_fd);
        t->pty_fd = -1;
    }
    if (t->pid > 0) {
        kill(t->pid, SIGHUP);
        g_child_watch_add(t->pid, reap_child_cb, NULL);
        t->pid = 0;
    }
    if (t->vt) {
        vterm_free(t->vt);
        t->vt = NULL;
        t->screen = NULL;
    }
    history_free(t);
    if (t->outbuf) g_byte_array_unref(t->outbuf);
    if (t->inbuf) g_byte_array_unref(t->inbuf);
    if (t->images) g_ptr_array_unref(t->images);
    if (t->rowbuf) g_free(t->rowbuf);
    if (t->font_desc) pango_font_description_free(t->font_desc);
    if (t->matches) g_ptr_array_unref(t->matches);
    g_free(t->search_query);
    g_free(t->title);
    g_free(t);
}

static const char *cursor_shape_name_from_cfg(MtConfig *cfg) {
    return cfg && cfg->cursor_shape ? cfg->cursor_shape : "block";
}

MtTerm *mt_term_new(MtConfig *cfg, const char *cwd, char **argv, MtTermCallbacks *callbacks) {
    MtTerm *t = g_new0(MtTerm, 1);
    t->cfg = cfg;
    t->theme = cfg->theme;
    t->pty_fd = -1;
    t->font_size = cfg->font_size;
    t->zoom = 1.0;
    t->cursor_visible = TRUE;
    t->blink_on = TRUE;
    t->blink_enabled = cfg->cursor_blink;
    t->cursor_shape = 0;
    if (!g_ascii_strcasecmp(cursor_shape_name_from_cfg(cfg), "bar")) t->cursor_shape = 1;
    else if (!g_ascii_strcasecmp(cursor_shape_name_from_cfg(cfg), "underline")) t->cursor_shape = 2;
    t->outbuf = g_byte_array_new();
    t->images = g_ptr_array_new_with_free_func(mt_image_free);
    if (callbacks) t->cb = *callbacks;

    history_init(t);

    t->widget = gtk_drawing_area_new();
    gtk_widget_set_can_focus(t->widget, TRUE);
    gtk_widget_set_hexpand(t->widget, TRUE);
    gtk_widget_set_vexpand(t->widget, TRUE);
    gtk_widget_add_events(t->widget,
        GDK_KEY_PRESS_MASK | GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
        GDK_POINTER_MOTION_MASK | GDK_BUTTON_MOTION_MASK |
        GDK_BUTTON1_MOTION_MASK | GDK_BUTTON2_MOTION_MASK | GDK_BUTTON3_MOTION_MASK |
        GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK |
        GDK_FOCUS_CHANGE_MASK | GDK_STRUCTURE_MASK);

    t->rows = 24;
    t->cols = 80;
    t->rowbuf = g_new0(VTermScreenCell, t->cols);
    term_update_metrics(t);

    GdkRGBA bg;
    bg.red = ((t->theme.bg >> 16) & 0xff) / 255.0;
    bg.green = ((t->theme.bg >> 8) & 0xff) / 255.0;
    bg.blue = (t->theme.bg & 0xff) / 255.0;
    bg.alpha = 0.0;
    gtk_widget_override_background_color(t->widget, GTK_STATE_FLAG_NORMAL, &bg);

    g_object_set_data_full(G_OBJECT(t->widget), "mt-term", t, term_free);
    g_signal_connect(t->widget, "draw", G_CALLBACK(on_draw), t);
    g_signal_connect(t->widget, "key-press-event", G_CALLBACK(on_key_press), t);
    g_signal_connect(t->widget, "button-press-event", G_CALLBACK(on_button_press), t);
    g_signal_connect(t->widget, "button-release-event", G_CALLBACK(on_button_release), t);
    g_signal_connect(t->widget, "motion-notify-event", G_CALLBACK(on_motion), t);
    g_signal_connect(t->widget, "scroll-event", G_CALLBACK(on_scroll), t);
    g_signal_connect(t->widget, "focus-in-event", G_CALLBACK(on_focus_in), t);
    g_signal_connect(t->widget, "focus-out-event", G_CALLBACK(on_focus_out), t);
    g_signal_connect(t->widget, "size-allocate", G_CALLBACK(on_size_allocate), t);
    g_signal_connect(t->widget, "destroy", G_CALLBACK(on_widget_destroy), t);

    t->vt = vterm_new(t->rows, t->cols);
    vterm_set_utf8(t->vt, 1);
    t->screen = vterm_obtain_screen(t->vt);
    vterm_screen_enable_altscreen(t->screen, 1);
    vterm_screen_enable_reflow(t->screen, 1);
    vterm_screen_set_callbacks(t->screen, &screen_cbs, t);
    vterm_screen_set_damage_merge(t->screen, VTERM_DAMAGE_SCROLL);
    vterm_output_set_callback(t->vt, output_cb, t);
    vterm_screen_reset(t->screen, 1);

    spawn_child(t, cwd, argv);
    t->blink_timer = g_timeout_add(530, blink_tick, t);
    return t;
}

GtkWidget *mt_term_widget(MtTerm *t) { return t ? t->widget : NULL; }
GtkWidget *mt_term_root(MtTerm *t) { return t ? t->widget : NULL; }
gboolean mt_term_is_closed(MtTerm *t) { return !t || t->dead || t->closing; }
const char *mt_term_title(MtTerm *t) { return (t && t->title && *t->title) ? t->title : "ATLAS-Terminal"; }

char *mt_term_cwd(MtTerm *t) {
    if (!t) return NULL;
    if (t->pid > 0) {
        char path[64];
        snprintf(path, sizeof path, "/proc/%d/cwd", (int)t->pid);
        char *res = g_file_read_link(path, NULL);
        if (res) return res;
    }
    return g_strdup(g_get_home_dir());
}

void mt_term_focus(MtTerm *t) {
    if (t && t->widget) gtk_widget_grab_focus(t->widget);
}

void mt_term_close(MtTerm *t) {
    if (!t) return;
    t->closing = TRUE;
    if (t->widget) {
        GtkWidget *parent = gtk_widget_get_parent(t->widget);
        if (parent) gtk_container_remove(GTK_CONTAINER(parent), t->widget);
        else gtk_widget_destroy(t->widget);
    }
}

void mt_term_apply_config(MtTerm *t) {
    if (!t || t->dead || !t->cfg) return;
    t->theme = t->cfg->theme;
    t->font_size = t->cfg->font_size;
    GdkRGBA bg;
    bg.red = ((t->theme.bg >> 16) & 0xff) / 255.0;
    bg.green = ((t->theme.bg >> 8) & 0xff) / 255.0;
    bg.blue = (t->theme.bg & 0xff) / 255.0;
    bg.alpha = 0.0;
    if (t->widget) gtk_widget_override_background_color(t->widget, GTK_STATE_FLAG_NORMAL, &bg);
    term_update_metrics(t);
    term_resize_grid(t);
    term_redraw(t);
}

void mt_term_zoom(MtTerm *t, double delta) {
    if (!t) return;
    double new_size = t->font_size + delta;
    if (new_size < 5.0) new_size = 5.0;
    if (new_size > 42.0) new_size = 42.0;
    if (fabs(new_size - t->font_size) < 0.01) return;
    t->font_size = new_size;
    term_update_metrics(t);
    term_resize_grid(t);
    term_redraw(t);
}

static gboolean flash_off_cb(gpointer data) {
    MtTerm *t = data;
    t->flash_timer = 0;
    if (!t->dead) {
        t->flash_active = FALSE;
        term_redraw(t);
    }
    return G_SOURCE_REMOVE;
}

void mt_term_flash(MtTerm *t) {
    if (!t || t->dead) return;
    t->flash_active = TRUE;
    if (t->flash_timer) g_source_remove(t->flash_timer);
    t->flash_timer = g_timeout_add(140, flash_off_cb, t);
    term_redraw(t);
}

void mt_term_zoom_reset(MtTerm *t) {
    if (!t) return;
    t->font_size = t->cfg->font_size;
    term_update_metrics(t);
    term_resize_grid(t);
    term_redraw(t);
}

void mt_term_set_font_size(MtTerm *t, double size) {
    if (!t) return;
    if (size < 5.0) size = 5.0;
    if (size > 42.0) size = 42.0;
    t->font_size = size;
    term_update_metrics(t);
    term_resize_grid(t);
    term_redraw(t);
}

double mt_term_font_size(MtTerm *t) { return t ? t->font_size : 0; }

