#define _GNU_SOURCE
#include <locale.h>
#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <gdk/gdkkeysyms.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#include <X11/Xatom.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#include "config.h"
#include "termview.h"

#define APP_ID "dev.atlas.AtlasTerminal"
#define APP_VERSION "0.1.0"

typedef struct MtWindow MtWindow;
typedef struct MtTab MtTab;

struct MtTab {
    MtWindow *win;
    GtkWidget *wrapper;
    GtkWidget *root;
    GtkWidget *tab_widget;   /* box holding title + close button */
    GtkWidget *label;
    GtkWidget *close_button;
    MtTerm *term;
    int page_num;
};

struct MtWindow {
    GtkApplication *app;
    MtConfig *cfg;
    GtkWidget *window;
    GtkWidget *vbox;
    GtkWidget *notebook;
    GtkWidget *overlay;
    GtkWidget *hud_label;
    guint hud_timeout;
    GtkWidget *statusline;
    GtkWidget *status_cwd;
    GtkWidget *status_branch;
    GtkWidget *status_meta;
    GtkWidget *pulse_area;
    guint status_timer;
    guint pulse_timer;
    guint status_tick_n;
    char *status_last_cwd;
    char *status_branch_cache;
    char *status_theme_cache;
    char *status_published;
    double pulse_phase;
    double pulse_intensity;
    GtkWidget *search_revealer;
    GtkWidget *search_entry;
    GtkWidget *search_label;
    MtTab *active_tab;
    MtTerm *active_term;
    GList *tabs;
    GtkWidget *menu_button;
    GtkWidget *theme_buttons[5];
    gboolean blur_region_set;
};

static const char *const THEME_NAMES[] = {
    "atlas", "dracula", "catppuccin", "nord", "gruvbox"
};
#define THEME_COUNT ((int)(sizeof(THEME_NAMES) / sizeof(THEME_NAMES[0])))

static void window_new_tab(MtWindow *win, const char *cwd, char **argv, gboolean focus);
static void ensure_tab_term_valid(MtTab *tab);

static void window_close_term(MtWindow *win, MtTerm *term);
static void window_split_term(MtWindow *win, GtkOrientation orientation);
static void update_window_title(MtWindow *win);
static void update_tab_label(MtTab *tab);
static MtTab *window_active_tab(MtWindow *win);
static void close_tab(MtWindow *win, MtTab *tab);
static void update_tabbar_visibility(MtWindow *win);
static void apply_config_to_window(MtWindow *win);
static void update_theme_menu_labels(MtWindow *win);
static void schedule_focus(MtTerm *term);
static void search_update_label(MtWindow *win);
static void install_css(const MtTheme *theme, const MtConfig *cfg);
static void update_blur_region(MtWindow *win);
static void window_adjust_opacity(MtWindow *win, double delta);
static void window_toggle_statusline(MtWindow *win);
static void resonance_trigger(MtWindow *win);
static void statusline_update(MtWindow *win);
static void status_clear_if_owner(void);
static void hud_show(MtWindow *win, const char *text);

static MtTab *tab_for_term(MtWindow *win, MtTerm *term) {
    for (GList *l = win->tabs; l; l = l->next) {
        MtTab *tab = l->data;
        if (tab->term == term) return tab;
    }
    /* maybe split pane: find by walking widgets */
    GtkWidget *tw = mt_term_widget(term);
    if (!tw) return NULL;
    for (GList *l = win->tabs; l; l = l->next) {
        MtTab *tab = l->data;
        GtkWidget *p = tw;
        while (p) {
            if (p == tab->wrapper) return tab;
            p = gtk_widget_get_parent(p);
        }
    }
    return NULL;
}

static void update_tab_label(MtTab *tab) {
    if (!tab || !tab->label) return;
    const char *title = tab->term && !mt_term_is_closed(tab->term) ? mt_term_title(tab->term) : "ATLAS-Terminal";
    if (!title || !*title) title = "ATLAS-Terminal";
    char *short_title = g_strdup(title);
    if (g_utf8_strlen(short_title, -1) > 40) {
        char *cut = g_utf8_offset_to_pointer(short_title, 38);
        *cut = 0;
        char *tmp = g_strconcat(short_title, "…", NULL);
        g_free(short_title);
        short_title = tmp;
    }
    gtk_label_set_text(GTK_LABEL(tab->label), short_title);
    g_free(short_title);
}

static void update_window_title(MtWindow *win) {
    if (!win || !win->window) return;
    MtTerm *active = win->active_term;
    if (win->active_tab && win->active_tab->term && !mt_term_is_closed(win->active_tab->term))
        active = win->active_tab->term;
    const char *title = (active && !mt_term_is_closed(active)) ? mt_term_title(active) : NULL;
    if (!title || !*title || !g_strcmp0(title, "ATLAS-Terminal")) {
        gtk_window_set_title(GTK_WINDOW(win->window), "ATLAS-Terminal");
    } else {
        char *t = g_strdup_printf("%s — ATLAS-Terminal", title);
        gtk_window_set_title(GTK_WINDOW(win->window), t);
        g_free(t);
    }
}

/* ---------- term callbacks ---------- */

typedef struct {
    GtkWidget *widget; /* strong ref to widget */
} CloseReq;

static gboolean close_req_idle(gpointer data) {
    CloseReq *req = data;
    MtTerm *t = g_object_get_data(G_OBJECT(req->widget), "mt-term");
    if (t && !mt_term_is_closed(t)) {
        /* find window via toplevel widget */
        GtkWidget *top = gtk_widget_get_toplevel(req->widget);
        MtWindow *win = top ? g_object_get_data(G_OBJECT(top), "mt-window") : NULL;
        if (win) window_close_term(win, t);
    }
    g_object_unref(req->widget);
    g_free(req);
    return G_SOURCE_REMOVE;
}

static void term_cb_exit(MtTerm *term, gpointer data) {
    (void)data;
    if (mt_term_is_closed(term)) return;
    GtkWidget *w = mt_term_widget(term);
    if (!w) return;
    CloseReq *req = g_new0(CloseReq, 1);
    req->widget = g_object_ref(w);
    g_idle_add(close_req_idle, req);
}

static void term_cb_title(MtTerm *term, gpointer data) {
    MtTab *tab = data;
    if (!tab || !tab->win) return;
    update_tab_label(tab);
    if (tab->win->active_term == term) update_window_title(tab->win);
}

static void term_cb_focus(MtTerm *term, gpointer data) {
    MtTab *tab = data;
    if (!tab || !tab->win) return;
    tab->win->active_term = term;
    tab->win->active_tab = tab;
    update_window_title(tab->win);
    statusline_update(tab->win);
}

static void term_cb_activity(MtTerm *term, gpointer data) {
    (void)term;
    MtTab *tab = data;
    if (tab && tab->win) resonance_trigger(tab->win);
}

static void term_cb_copy(MtTerm *term, gpointer data) {
    (void)term;
    MtTab *tab = data;
    if (tab && tab->win) hud_show(tab->win, "Copied");
}

static void term_cb_bell(MtTerm *term, gpointer data) {
    MtTab *tab = data;
    if (!tab || !tab->win || !tab->win->cfg) return;
    int mode = tab->win->cfg->bell;
    if (mode == 1) {
        GdkDisplay *display = gdk_display_get_default();
        if (display) gdk_display_beep(display);
    } else if (mode == 2) {
        mt_term_flash(term);
    }
}

static MtTermCallbacks make_term_callbacks(MtTab *tab) {
    MtTermCallbacks cbs = {0};
    cbs.on_title = term_cb_title;
    cbs.on_exit = term_cb_exit;
    cbs.on_focus = term_cb_focus;
    cbs.on_bell = term_cb_bell;
    cbs.on_activity = term_cb_activity;
    cbs.on_copy = term_cb_copy;
    cbs.user_data = tab;
    return cbs;
}

/* ---------- tab / pane management ---------- */

static MtTab *window_active_tab(MtWindow *win) {
    if (!win) return NULL;
    int page = gtk_notebook_get_current_page(GTK_NOTEBOOK(win->notebook));
    if (page < 0) return win->active_tab;
    GtkWidget *page_widget = gtk_notebook_get_nth_page(GTK_NOTEBOOK(win->notebook), page);
    if (!page_widget) return win->active_tab;
    MtTab *tab = g_object_get_data(G_OBJECT(page_widget), "mt-tab");
    return tab ? tab : win->active_tab;
}

static void sync_tab_pages(MtWindow *win) {
    int n = gtk_notebook_get_n_pages(GTK_NOTEBOOK(win->notebook));
    for (int i = 0; i < n; i++) {
        GtkWidget *page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(win->notebook), i);
        MtTab *tab = page ? g_object_get_data(G_OBJECT(page), "mt-tab") : NULL;
        if (tab) tab->page_num = i;
    }
}

static void update_tabbar_visibility(MtWindow *win) {
    if (!win || !win->notebook) return;
    int n = gtk_notebook_get_n_pages(GTK_NOTEBOOK(win->notebook));
    gboolean show = TRUE;
    if (win->cfg && win->cfg->hide_single_tab && n <= 1) show = FALSE;
    gtk_notebook_set_show_tabs(GTK_NOTEBOOK(win->notebook), show);
    update_blur_region(win);
}

static MtTab *tab_at_notebook_coords(MtWindow *win, double x, double y, gboolean *over_close) {
    if (over_close) *over_close = FALSE;
    if (!win || !win->notebook) return NULL;
    GtkNotebook *nb = GTK_NOTEBOOK(win->notebook);
    int n = gtk_notebook_get_n_pages(nb);
    for (int i = 0; i < n; i++) {
        GtkWidget *page = gtk_notebook_get_nth_page(nb, i);
        MtTab *tab = page ? g_object_get_data(G_OBJECT(page), "mt-tab") : NULL;
        if (!tab || !tab->tab_widget) continue;
        int tx = 0, ty = 0;
        if (!gtk_widget_translate_coordinates(tab->tab_widget, win->notebook, 0, 0, &tx, &ty)) continue;
        int tw = gtk_widget_get_allocated_width(tab->tab_widget);
        int th = gtk_widget_get_allocated_height(tab->tab_widget);
        if (x >= tx && x < tx + tw && y >= ty && y < ty + th) {
            if (over_close && tab->close_button) {
                int bx = 0, by = 0;
                if (gtk_widget_translate_coordinates(tab->close_button, win->notebook, 0, 0, &bx, &by)) {
                    int bw = gtk_widget_get_allocated_width(tab->close_button);
                    int bh = gtk_widget_get_allocated_height(tab->close_button);
                    if (bw <= 0) bw = 18;
                    if (bh <= 0) bh = th;
                    /* a little extra margin makes the small × easier to hit */
                    if (x >= bx - 2 && x < bx + bw + 2 && y >= by && y < by + bh) *over_close = TRUE;
                }
            }
            return tab;
        }
    }
    return NULL;
}

static MtTab *tab_for_tab_widget(MtWindow *win, GtkWidget *tab_widget) {
    if (!win || !tab_widget) return NULL;
    for (GList *l = win->tabs; l; l = l->next) {
        MtTab *tab = l->data;
        if (tab->tab_widget == tab_widget) return tab;
    }
    return NULL;
}

static void close_tab_button_cb(GtkButton *btn, gpointer data) {
    MtWindow *win = data;
    if (!win) return;
    GtkWidget *tab_widget = gtk_widget_get_parent(GTK_WIDGET(btn));
    MtTab *tab = tab_for_tab_widget(win, tab_widget);
    if (tab) close_tab(win, tab);
}

static gboolean notebook_press_cb(GtkWidget *widget, GdkEventButton *ev, gpointer data) {
    MtWindow *win = data;
    if (!win || ev->type != GDK_BUTTON_PRESS) return FALSE;
    gboolean over_close = FALSE;
    MtTab *tab = tab_at_notebook_coords(win, ev->x, ev->y, &over_close);
    if (!tab) return FALSE;
    if (ev->button == 2) {
        /* middle click anywhere on a tab closes it */
        close_tab(win, tab);
        return TRUE;
    }
    if (ev->button == 1 && over_close) {
        close_tab(win, tab);
        return TRUE;
    }
    return FALSE;
}

static void close_tab(MtWindow *win, MtTab *tab) {
    if (!win || !tab) return;
    if (!g_list_find(win->tabs, tab)) return;
    win->tabs = g_list_remove(win->tabs, tab);
    if (win->active_tab == tab) {
        win->active_tab = NULL;
        win->active_term = NULL;
    }
    GtkNotebook *nb = GTK_NOTEBOOK(win->notebook);
    int n = gtk_notebook_get_n_pages(nb);
    for (int i = 0; i < n; i++) {
        GtkWidget *page = gtk_notebook_get_nth_page(nb, i);
        if (page == tab->wrapper) {
            gtk_notebook_remove_page(nb, i);
            break;
        }
    }
    sync_tab_pages(win);
    if (gtk_notebook_get_n_pages(nb) == 0) {
        if (win->window) gtk_widget_destroy(win->window);
        return;
    }
    update_tabbar_visibility(win);
    int cur = gtk_notebook_get_current_page(nb);
    GtkWidget *page = gtk_notebook_get_nth_page(nb, cur);
    MtTab *nt = page ? g_object_get_data(G_OBJECT(page), "mt-tab") : NULL;
    if (nt) {
        win->active_tab = nt;
        win->active_term = nt->term;
        update_window_title(win);
        if (nt->term) schedule_focus(nt->term);
        search_update_label(win);
    }
}

static void window_close_term(MtWindow *win, MtTerm *term) {
    if (!win || !term) return;
    MtTab *tab = tab_for_term(win, term);
    if (!tab) return;
    GtkWidget *w = mt_term_widget(term);
    if (!w) return;
    GtkWidget *parent = gtk_widget_get_parent(w);
    if (!parent) return;
    if (parent == tab->wrapper || !GTK_IS_PANED(parent)) {
        /* last pane in tab */
        if (tab->term == term) {
            /* pick another term in this tab if split exists */
            GtkWidget *other = NULL;
            if (GTK_IS_PANED(tab->root)) other = NULL;
            (void)other;
        }
        close_tab(win, tab);
        return;
    }
    GtkPaned *paned = GTK_PANED(parent);
    GtkWidget *sibling;
    gboolean first = gtk_paned_get_child1(paned) == w;
    sibling = first ? gtk_paned_get_child2(paned) : gtk_paned_get_child1(paned);
    if (!sibling) {
        close_tab(win, tab);
        return;
    }
    GtkWidget *grand = gtk_widget_get_parent(GTK_WIDGET(paned));
    gboolean grand_is_paned = grand && GTK_IS_PANED(grand);
    gboolean grand_first = grand_is_paned && gtk_paned_get_child1(GTK_PANED(grand)) == GTK_WIDGET(paned);
    g_object_ref(sibling);
    gtk_container_remove(GTK_CONTAINER(paned), sibling);
    /* paned still holds w; removing paned from grandparent destroys paned + w */
    gtk_container_remove(GTK_CONTAINER(grand), GTK_WIDGET(paned));
    if (grand_is_paned) {
        if (grand_first) gtk_paned_pack1(GTK_PANED(grand), sibling, TRUE, TRUE);
        else gtk_paned_pack2(GTK_PANED(grand), sibling, TRUE, TRUE);
    } else if (GTK_IS_BOX(grand)) {
        gtk_box_pack_start(GTK_BOX(grand), sibling, TRUE, TRUE, 0);
        if (grand == tab->wrapper) tab->root = sibling;
    }
    gtk_widget_show_all(sibling);
    g_object_unref(sibling);
    if (tab->term == term) tab->term = NULL;
    ensure_tab_term_valid(tab);
    if (tab->term && !mt_term_is_closed(tab->term)) {
        win->active_term = tab->term;
        win->active_tab = tab;
        gtk_widget_grab_focus(mt_term_widget(tab->term));
        update_window_title(win);
    }
}

static void ensure_tab_term_valid(MtTab *tab) {
    if (!tab) return;
    if (tab->term && !mt_term_is_closed(tab->term) && gtk_widget_get_parent(mt_term_widget(tab->term))) return;
    /* walk wrapper descendants to find a live term */
    GtkWidget *stack[64];
    int sp = 0;
    stack[sp++] = tab->wrapper;
    while (sp > 0) {
        GtkWidget *w = stack[--sp];
        MtTerm *t = g_object_get_data(G_OBJECT(w), "mt-term");
        if (t && !mt_term_is_closed(t)) {
            tab->term = t;
            return;
        }
        if (GTK_IS_PANED(w)) {
            GtkWidget *c1 = gtk_paned_get_child1(GTK_PANED(w));
            GtkWidget *c2 = gtk_paned_get_child2(GTK_PANED(w));
            if (c1 && sp < 63) stack[sp++] = c1;
            if (c2 && sp < 63) stack[sp++] = c2;
        } else if (GTK_IS_CONTAINER(w)) {
            GList *children = gtk_container_get_children(GTK_CONTAINER(w));
            for (GList *l = children; l; l = l->next) {
                if (sp < 63) stack[sp++] = l->data;
            }
            g_list_free(children);
        }
    }
}

typedef struct {
    GtkWidget *paned;
    GtkOrientation orientation;
} SplitPosReq;

static gboolean split_pos_idle(gpointer data) {
    SplitPosReq *req = data;
    if (req->paned) {
        int w = gtk_widget_get_allocated_width(req->paned);
        int h = gtk_widget_get_allocated_height(req->paned);
        int pos = req->orientation == GTK_ORIENTATION_HORIZONTAL ? w / 2 : h / 2;
        if (pos > 0) gtk_paned_set_position(GTK_PANED(req->paned), pos);
        g_object_unref(req->paned);
    }
    g_free(req);
    return G_SOURCE_REMOVE;
}

static void schedule_split_position(GtkWidget *paned, GtkOrientation orientation) {
    SplitPosReq *req = g_new0(SplitPosReq, 1);
    req->paned = g_object_ref(paned);
    req->orientation = orientation;
    /* delay slightly so allocation settles */
    g_timeout_add(60, split_pos_idle, req);
}

static void window_split_term(MtWindow *win, GtkOrientation orientation) {
    MtTab *tab = window_active_tab(win);
    if (!tab) return;
    ensure_tab_term_valid(tab);
    MtTerm *active = win->active_term;
    if (!active || mt_term_is_closed(active)) active = tab->term;
    if (!active || mt_term_is_closed(active)) return;
    GtkWidget *w = mt_term_widget(active);
    GtkWidget *parent = gtk_widget_get_parent(w);
    if (!w || !parent) return;

    char *cwd = mt_term_cwd(active);
    MtTermCallbacks cbs = make_term_callbacks(tab);
    MtTerm *newterm = mt_term_new(win->cfg, cwd, NULL, &cbs);
    g_free(cwd);
    GtkWidget *nw = mt_term_widget(newterm);

    gboolean p_is_paned = GTK_IS_PANED(parent);
    gboolean first = p_is_paned && gtk_paned_get_child1(GTK_PANED(parent)) == w;
    GtkWidget *paned = gtk_paned_new(orientation);
    g_object_ref(w);
    gtk_container_remove(GTK_CONTAINER(parent), w);
    gtk_paned_pack1(GTK_PANED(paned), w, TRUE, TRUE);
    g_object_unref(w);
    gtk_paned_pack2(GTK_PANED(paned), nw, TRUE, TRUE);
    if (p_is_paned) {
        if (first) gtk_paned_pack1(GTK_PANED(parent), paned, TRUE, TRUE);
        else gtk_paned_pack2(GTK_PANED(parent), paned, TRUE, TRUE);
    } else if (GTK_IS_BOX(parent)) {
        gtk_box_pack_start(GTK_BOX(parent), paned, TRUE, TRUE, 0);
        if (parent == tab->wrapper) tab->root = paned;
    }
    gtk_widget_show_all(paned);
    schedule_split_position(paned, orientation);
    tab->term = newterm;
    win->active_term = newterm;
    win->active_tab = tab;
    gtk_widget_grab_focus(nw);
    update_window_title(win);
}

typedef struct {
    GtkWidget *widget;
} FocusReq;

static gboolean focus_req_idle(gpointer data) {
    FocusReq *req = data;
    if (req->widget) {
        if (gtk_widget_get_realized(req->widget) && gtk_widget_get_mapped(req->widget)) {
            gtk_widget_grab_focus(req->widget);
        }
        g_object_unref(req->widget);
    }
    g_free(req);
    return G_SOURCE_REMOVE;
}

static void schedule_focus(MtTerm *term) {
    if (!term) return;
    GtkWidget *w = mt_term_widget(term);
    if (!w) return;
    FocusReq *req = g_new0(FocusReq, 1);
    req->widget = g_object_ref(w);
    g_idle_add(focus_req_idle, req);
}

static void window_new_tab(MtWindow *win, const char *cwd, char **argv, gboolean focus) {
    MtTab *tab = g_new0(MtTab, 1);
    tab->win = win;
    tab->wrapper = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(tab->wrapper, TRUE);
    gtk_widget_set_vexpand(tab->wrapper, TRUE);

    MtTermCallbacks cbs = make_term_callbacks(tab);
    MtTerm *term = mt_term_new(win->cfg, cwd, argv, &cbs);
    tab->term = term;
    tab->root = mt_term_widget(term);
    gtk_box_pack_start(GTK_BOX(tab->wrapper), tab->root, TRUE, TRUE, 0);
    g_object_set_data_full(G_OBJECT(tab->wrapper), "mt-tab", tab, g_free);

    tab->tab_widget = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    tab->label = gtk_label_new("ATLAS-Terminal");
    gtk_label_set_ellipsize(GTK_LABEL(tab->label), PANGO_ELLIPSIZE_END);
    gtk_label_set_width_chars(GTK_LABEL(tab->label), 16);
    gtk_label_set_max_width_chars(GTK_LABEL(tab->label), 28);
    tab->close_button = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(tab->close_button), GTK_RELIEF_NONE);
    gtk_widget_set_can_focus(tab->close_button, FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(tab->close_button), "tab-close");
    g_signal_connect(tab->close_button, "clicked", G_CALLBACK(close_tab_button_cb), win);
    gtk_box_pack_start(GTK_BOX(tab->tab_widget), tab->label, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(tab->tab_widget), tab->close_button, FALSE, FALSE, 0);

    win->tabs = g_list_append(win->tabs, tab);
    gtk_widget_show_all(tab->wrapper);
    gtk_widget_show_all(tab->tab_widget);
    int page = gtk_notebook_append_page(GTK_NOTEBOOK(win->notebook), tab->wrapper, tab->tab_widget);
    sync_tab_pages(win);
    if (focus || page == 0) {
        win->active_tab = tab;
        win->active_term = term;
        gtk_notebook_set_current_page(GTK_NOTEBOOK(win->notebook), page);
    }
    update_tab_label(tab);
    update_window_title(win);
    update_tabbar_visibility(win);
    if (focus) schedule_focus(term);
}

/* ---------- actions / search ---------- */

static void window_attach_overlay(MtWindow *win) {
    win->overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(win->overlay), win->vbox);
    gtk_container_add(GTK_CONTAINER(win->window), win->overlay);
}

static void window_new_window_action(MtWindow *win) {
    if (!win) return;
    MtWindow *cur = win;
    MtTab *curtab = window_active_tab(win);
    if (curtab) ensure_tab_term_valid(curtab);
    if ((!cur->active_term || mt_term_is_closed(cur->active_term)) && curtab && curtab->term && !mt_term_is_closed(curtab->term))
        cur->active_term = curtab->term;
    char *cwd = cur->active_term && !mt_term_is_closed(cur->active_term) ? mt_term_cwd(cur->active_term) : NULL;
    MtWindow *nw = g_new0(MtWindow, 1);
    nw->app = win->app;
    nw->cfg = win->cfg;
    nw->window = gtk_application_window_new(GTK_APPLICATION(win->app));
    gtk_window_set_title(GTK_WINDOW(nw->window), "ATLAS-Terminal");
    gtk_window_set_default_size(GTK_WINDOW(nw->window), nw->cfg->window_width, nw->cfg->window_height);
    gtk_window_set_icon_name(GTK_WINDOW(nw->window), "atlas-terminal");
    nw->vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    window_attach_overlay(nw);
    gtk_window_set_titlebar(GTK_WINDOW(nw->window), NULL);
    /* build rest via helper below */
    extern void mt_build_window_ui(MtWindow *w, const char *cwd);
    mt_build_window_ui(nw, cwd);
    g_free(cwd);
}

static void search_update_label(MtWindow *win) {
    if (!win || !win->search_label) return;
    MtTerm *t = win->active_term;
    if (!t || mt_term_is_closed(t) || !win->search_revealer || !gtk_revealer_get_reveal_child(GTK_REVEALER(win->search_revealer))) {
        gtk_label_set_text(GTK_LABEL(win->search_label), "");
        return;
    }
    int n = mt_term_search_count(t);
    int idx = mt_term_search_index(t);
    if (n == 0) gtk_label_set_text(GTK_LABEL(win->search_label), "no matches");
    else {
        char *s = g_strdup_printf("%d/%d", idx >= 0 ? idx + 1 : 1, n);
        gtk_label_set_text(GTK_LABEL(win->search_label), s);
        g_free(s);
    }
}

static void search_changed(GtkEditable *editable, gpointer data) {
    MtWindow *win = data;
    MtTerm *t = win->active_term;
    if (!t || mt_term_is_closed(t)) return;
    mt_term_search_set(t, gtk_entry_get_text(GTK_ENTRY(editable)));
    search_update_label(win);
}

static void search_step_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    MtWindow *win = data;
    MtTerm *t = win->active_term;
    if (!t || mt_term_is_closed(t)) return;
    mt_term_search_step(t, TRUE);
    search_update_label(win);
}

static void search_prev_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    MtWindow *win = data;
    MtTerm *t = win->active_term;
    if (!t || mt_term_is_closed(t)) return;
    mt_term_search_step(t, FALSE);
    search_update_label(win);
}

static void search_close_clicked(GtkButton *btn, gpointer data);

static gboolean search_key_press(GtkWidget *widget, GdkEventKey *ev, gpointer data) {
    (void)widget;
    MtWindow *win = data;
    if (ev->keyval == GDK_KEY_Escape) {
        search_close_clicked(NULL, win);
        return TRUE;
    }
    if (ev->keyval == GDK_KEY_Return || ev->keyval == GDK_KEY_KP_Enter) {
        MtTerm *t = win->active_term;
        if (t && !mt_term_is_closed(t)) {
            mt_term_search_step(t, !(ev->state & GDK_SHIFT_MASK));
            search_update_label(win);
        }
        return TRUE;
    }
    return FALSE;
}

static void search_close_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    MtWindow *win = data;
    if (!win) return;
    MtTerm *t = win->active_term;
    if (t && !mt_term_is_closed(t)) mt_term_search_clear(t);
    gtk_revealer_set_reveal_child(GTK_REVEALER(win->search_revealer), FALSE);
    if (t && !mt_term_is_closed(t)) mt_term_focus(t);
}

static void window_find_toggle(MtWindow *win) {
    if (!win) return;
    gboolean visible = gtk_revealer_get_reveal_child(GTK_REVEALER(win->search_revealer));
    if (visible) {
        search_close_clicked(NULL, win);
        return;
    }
    gtk_revealer_set_reveal_child(GTK_REVEALER(win->search_revealer), TRUE);
    gtk_entry_set_text(GTK_ENTRY(win->search_entry), "");
    gtk_widget_grab_focus(win->search_entry);
    search_update_label(win);
}

static void window_new_tab_here(MtWindow *win) {
    if (!win) return;
    char *cwd = NULL;
    MtTab *tab = window_active_tab(win);
    if (tab) ensure_tab_term_valid(tab);
    if (win->active_term && !mt_term_is_closed(win->active_term)) cwd = mt_term_cwd(win->active_term);
    if (!cwd && tab && tab->term && !mt_term_is_closed(tab->term)) cwd = mt_term_cwd(tab->term);
    window_new_tab(win, cwd, NULL, TRUE);
    g_free(cwd);
}

static void menu_new_tab(GtkButton *b, gpointer data) { (void)b; window_new_tab_here(data); }
static void menu_new_window(GtkButton *b, gpointer data) { (void)b; window_new_window_action(data); }
static void menu_split_right(GtkButton *b, gpointer data) { (void)b; window_split_term(data, GTK_ORIENTATION_HORIZONTAL); }
static void menu_split_down(GtkButton *b, gpointer data) { (void)b; window_split_term(data, GTK_ORIENTATION_VERTICAL); }
static void menu_close_tab(GtkButton *b, gpointer data) {
    (void)b;
    MtWindow *win = data;
    if (!win) return;
    MtTab *tab = window_active_tab(win);
    if (tab) close_tab(win, tab);
}

static void menu_reload_config(GtkButton *b, gpointer data) {
    (void)b;
    MtWindow *win = data;
    if (!win) return;
    if (win->menu_button) {
        GtkPopover *pop = gtk_menu_button_get_popover(GTK_MENU_BUTTON(win->menu_button));
        if (pop) gtk_widget_hide(GTK_WIDGET(pop));
    }
    MtConfig *fresh = mt_config_load();
    if (!fresh) return;
    MtConfig *cfg = win->cfg;
    g_free(cfg->font_family); cfg->font_family = fresh->font_family;
    g_free(cfg->shell); cfg->shell = fresh->shell;
    g_free(cfg->theme_name); cfg->theme_name = fresh->theme_name;
    g_free(cfg->cursor_shape); cfg->cursor_shape = fresh->cursor_shape;
    g_free(cfg->word_chars); cfg->word_chars = fresh->word_chars;
    cfg->font_size = fresh->font_size;
    cfg->scrollback = fresh->scrollback;
    cfg->padding = fresh->padding;
    cfg->cursor_blink = fresh->cursor_blink;
    cfg->cursor_trail = fresh->cursor_trail;
    cfg->copy_on_select = fresh->copy_on_select;
    cfg->scroll_lines = fresh->scroll_lines;
    cfg->bell = fresh->bell;
    cfg->hide_single_tab = fresh->hide_single_tab;
    cfg->window_width = fresh->window_width;
    cfg->window_height = fresh->window_height;
    cfg->theme = fresh->theme;
    g_free(fresh);
    apply_config_to_window(win);
    g_clear_pointer(&win->status_theme_cache, g_free);
    statusline_update(win);
    update_theme_menu_labels(win);
}

static void update_theme_menu_labels(MtWindow *win) {
    if (!win) return;
    const char *cur = win->cfg && win->cfg->theme_name ? win->cfg->theme_name : "atlas";
    for (int i = 0; i < THEME_COUNT; i++) {
        GtkWidget *b = win->theme_buttons[i];
        if (!b) continue;
        gboolean active = g_ascii_strcasecmp(cur, THEME_NAMES[i]) == 0;
        char *label = g_strdup_printf("%s %s", active ? "●" : "○", THEME_NAMES[i]);
        gtk_button_set_label(GTK_BUTTON(b), label);
        g_free(label);
    }
}

static void apply_theme_choice(MtWindow *origin, const char *name) {
    if (!origin || !origin->cfg || !name) return;
    const char *canon = "atlas";
    for (int i = 0; i < THEME_COUNT; i++) {
        if (!g_ascii_strcasecmp(THEME_NAMES[i], name)) {
            canon = THEME_NAMES[i];
            break;
        }
    }
    const MtTheme *base = mt_theme_lookup(canon);
    mt_config_save_theme(canon);
    GList *wins = origin->app ? gtk_application_get_windows(origin->app) : NULL;
    for (GList *l = wins; l; l = l->next) {
        MtWindow *w = g_object_get_data(G_OBJECT(l->data), "mt-window");
        if (!w || !w->cfg) continue;
        g_free(w->cfg->theme_name);
        w->cfg->theme_name = g_strdup(canon);
        w->cfg->theme = *base;
        apply_config_to_window(w);
        g_clear_pointer(&w->status_theme_cache, g_free);
        statusline_update(w);
        update_theme_menu_labels(w);
    }
    char *msg = g_strdup_printf("Theme: %s", canon);
    hud_show(origin, msg);
    g_free(msg);
}

static void menu_theme_selected(GtkButton *b, gpointer data) {
    MtWindow *win = data;
    const char *name = b ? g_object_get_data(G_OBJECT(b), "theme-name") : NULL;
    if (!win || !name) return;
    if (win->menu_button) {
        GtkPopover *pop = gtk_menu_button_get_popover(GTK_MENU_BUTTON(win->menu_button));
        if (pop) gtk_widget_hide(GTK_WIDGET(pop));
    }
    apply_theme_choice(win, name);
}

static void menu_close_pane(GtkButton *b, gpointer data) { (void)b; MtWindow *win = data; if (win->active_term) window_close_term(win, win->active_term); }
static void menu_copy(GtkButton *b, gpointer data) { (void)b; MtWindow *win = data; if (win->active_term) mt_term_copy(win->active_term); }
static void menu_select_all_copy(GtkButton *b, gpointer data) { (void)b; MtWindow *win = data; if (win->active_term) mt_term_select_all(win->active_term); }
static void menu_paste(GtkButton *b, gpointer data) { (void)b; MtWindow *win = data; if (win->active_term) mt_term_paste(win->active_term); }
static void menu_find(GtkButton *b, gpointer data) { (void)b; window_find_toggle(data); }
static void menu_zoom_in(GtkButton *b, gpointer data) { (void)b; MtWindow *win = data; if (win->active_term) mt_term_zoom(win->active_term, 1.0); }
static void menu_zoom_out(GtkButton *b, gpointer data) { (void)b; MtWindow *win = data; if (win->active_term) mt_term_zoom(win->active_term, -1.0); }
static void menu_zoom_reset(GtkButton *b, gpointer data) { (void)b; MtWindow *win = data; if (win->active_term) mt_term_zoom_reset(win->active_term); }
static void menu_more_opaque(GtkButton *b, gpointer data) { (void)b; window_adjust_opacity((MtWindow *)data, 0.05); }
static void menu_more_transparent(GtkButton *b, gpointer data) { (void)b; window_adjust_opacity((MtWindow *)data, -0.05); }
static void menu_toggle_statusline(GtkButton *b, gpointer data) { (void)b; window_toggle_statusline((MtWindow *)data); }
static void menu_clear_scrollback(GtkButton *b, gpointer data) { (void)b; MtWindow *win = data; if (win->active_term) mt_term_clear_scrollback(win->active_term); }
static void menu_fullscreen(GtkButton *b, gpointer data) {
    (void)b; MtWindow *win = data;
    GdkWindow *gw = gtk_widget_get_window(win->window);
    if (!gw) return;
    GdkWindowState st = gdk_window_get_state(gw);
    if (st & GDK_WINDOW_STATE_FULLSCREEN) gtk_window_unfullscreen(GTK_WINDOW(win->window));
    else gtk_window_fullscreen(GTK_WINDOW(win->window));
}
static void menu_quit(GtkButton *b, gpointer data) {
    (void)b; MtWindow *win = data;
    if (win->window) gtk_widget_destroy(win->window);
}

typedef struct {
    GtkWidget *window;
    int page;
} PageSwitchReq;

static gboolean page_switch_idle(gpointer data) {
    PageSwitchReq *req = data;
    MtWindow *win = req->window ? g_object_get_data(G_OBJECT(req->window), "mt-window") : NULL;
    if (win && win->notebook) {
        int n = gtk_notebook_get_n_pages(GTK_NOTEBOOK(win->notebook));
        if (req->page >= 0 && req->page < n) {
            gtk_notebook_set_current_page(GTK_NOTEBOOK(win->notebook), req->page);
            GtkWidget *page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(win->notebook), req->page);
            MtTab *tab = page ? g_object_get_data(G_OBJECT(page), "mt-tab") : NULL;
            if (tab) {
                ensure_tab_term_valid(tab);
                win->active_tab = tab;
                win->active_term = tab->term;
                update_window_title(win);
                if (tab->term && !mt_term_is_closed(tab->term)) schedule_focus(tab->term);
                search_update_label(win);
            }
        }
    }
    if (req->window) g_object_unref(req->window);
    g_free(req);
    return G_SOURCE_REMOVE;
}

static void schedule_page_switch(MtWindow *win, int page) {
    if (!win || !win->window) return;
    PageSwitchReq *req = g_new0(PageSwitchReq, 1);
    req->window = g_object_ref(win->window);
    req->page = page;
    g_idle_add(page_switch_idle, req);
}

/* ---------- keyboard shortcuts ---------- */

static gboolean window_key_press(GtkWidget *widget, GdkEventKey *ev, gpointer data) {
    (void)widget;
    MtWindow *win = data;
    guint state = ev->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_MOD1_MASK);
    guint kv = ev->keyval;
    gboolean ctrl = (state & GDK_CONTROL_MASK) != 0;
    gboolean shift = (state & GDK_SHIFT_MASK) != 0;
    gboolean alt = (state & GDK_MOD1_MASK) != 0;
    guint lk = gdk_keyval_to_lower(kv);

    if (kv == GDK_KEY_F11) { menu_fullscreen(NULL, win); return TRUE; }

    if (ctrl && shift) {
        if (lk == 'a') { if (win->active_term) mt_term_select_all(win->active_term); return TRUE; }
        if (lk == 't') { window_new_tab_here(win); return TRUE; }
        if (lk == 'w') { if (win->active_term) window_close_term(win, win->active_term); return TRUE; }
        if (lk == 'c') { if (win->active_term) mt_term_copy(win->active_term); return TRUE; }
        if (lk == 'v') { if (win->active_term) mt_term_paste(win->active_term); return TRUE; }
        if (lk == 'f') { window_find_toggle(win); return TRUE; }
        if (lk == 'n') { window_new_window_action(win); return TRUE; }
        if (lk == 'q') { if (win->window) gtk_widget_destroy(win->window); return TRUE; }
        if (lk == 'd') { window_split_term(win, GTK_ORIENTATION_HORIZONTAL); return TRUE; }
        if (lk == 'e') { window_split_term(win, GTK_ORIENTATION_VERTICAL); return TRUE; }
        if (lk == 'k') { if (win->active_term) mt_term_clear_scrollback(win->active_term); return TRUE; }
        if (lk == 'b') { window_toggle_statusline(win); return TRUE; }
        if (kv == GDK_KEY_Up) { window_adjust_opacity(win, 0.05); return TRUE; }
        if (kv == GDK_KEY_Down) { window_adjust_opacity(win, -0.05); return TRUE; }
        if (kv == GDK_KEY_plus || kv == GDK_KEY_equal || kv == GDK_KEY_KP_Add) {
            if (win->active_term) mt_term_zoom(win->active_term, 1.0);
            return TRUE;
        }
        if (kv == GDK_KEY_minus || kv == GDK_KEY_KP_Subtract) {
            if (win->active_term) mt_term_zoom(win->active_term, -1.0);
            return TRUE;
        }
        if (kv == GDK_KEY_0 || kv == GDK_KEY_parenright) {
            if (win->active_term) mt_term_zoom_reset(win->active_term);
            return TRUE;
        }
        if (kv == GDK_KEY_Tab || kv == GDK_KEY_ISO_Left_Tab || kv == GDK_KEY_Page_Down || kv == GDK_KEY_Page_Up) {
            GtkNotebook *nb = GTK_NOTEBOOK(win->notebook);
            int n = gtk_notebook_get_n_pages(nb);
            if (n <= 1) return TRUE;
            int cur = gtk_notebook_get_current_page(nb);
            gboolean forward = (kv == GDK_KEY_Tab || kv == GDK_KEY_Page_Down);
            cur = (cur + (forward ? 1 : -1) + n) % n;
            schedule_page_switch(win, cur);
            return TRUE;
        }
    }
    if (ctrl && !shift) {
        if (kv == GDK_KEY_Tab || kv == GDK_KEY_Page_Down) {
            GtkNotebook *nb = GTK_NOTEBOOK(win->notebook);
            int n = gtk_notebook_get_n_pages(nb);
            if (n > 1) schedule_page_switch(win, (gtk_notebook_get_current_page(nb) + 1) % n);
            return TRUE;
        }
        if (kv == GDK_KEY_ISO_Left_Tab || kv == GDK_KEY_Page_Up) {
            GtkNotebook *nb = GTK_NOTEBOOK(win->notebook);
            int n = gtk_notebook_get_n_pages(nb);
            if (n > 1) schedule_page_switch(win, (gtk_notebook_get_current_page(nb) - 1 + n) % n);
            return TRUE;
        }
    }
    if (alt && !ctrl && !shift && kv >= GDK_KEY_1 && kv <= GDK_KEY_9) {
        int idx = (int)(kv - GDK_KEY_1);
        int n = gtk_notebook_get_n_pages(GTK_NOTEBOOK(win->notebook));
        if (idx == 8) idx = n - 1;
        if (idx >= 0 && idx < n) schedule_page_switch(win, idx);
        return TRUE;
    }
    return FALSE;
}

static void switch_page_cb(GtkNotebook *nb, GtkWidget *page, guint num, gpointer data) {
    (void)nb; (void)num;
    MtWindow *win = data;
    MtTab *tab = page ? g_object_get_data(G_OBJECT(page), "mt-tab") : NULL;
    if (!tab) return;
    win->active_tab = tab;
    ensure_tab_term_valid(tab);
    win->active_term = tab->term;
    update_window_title(win);
    if (tab->term && !mt_term_is_closed(tab->term)) mt_term_focus(tab->term);
    search_update_label(win);
    statusline_update(win);
}

/* ---------- window building ---------- */

static void collect_terms_rec(GtkWidget *w, GList **out) {
    if (!w) return;
    MtTerm *t = g_object_get_data(G_OBJECT(w), "mt-term");
    if (t && !mt_term_is_closed(t)) *out = g_list_append(*out, t);
    if (GTK_IS_CONTAINER(w)) {
        GList *children = gtk_container_get_children(GTK_CONTAINER(w));
        for (GList *l = children; l; l = l->next) collect_terms_rec(l->data, out);
        g_list_free(children);
    }
}

static void apply_config_to_window(MtWindow *win) {
    if (!win || !win->cfg) return;
    install_css(&win->cfg->theme, win->cfg);
    update_blur_region(win);
    GList *terms = NULL;
    for (GList *l = win->tabs; l; l = l->next) {
        MtTab *tab = l->data;
        if (tab->wrapper) collect_terms_rec(tab->wrapper, &terms);
    }
    for (GList *l = terms; l; l = l->next) mt_term_apply_config(l->data);
    g_list_free(terms);
    update_tabbar_visibility(win);
}

static void window_destroy_cb(GtkWidget *widget, gpointer data) {
    (void)widget;
    MtWindow *win = data;
    if (win->hud_timeout) { g_source_remove(win->hud_timeout); win->hud_timeout = 0; }
    if (win->status_timer) { g_source_remove(win->status_timer); win->status_timer = 0; }
    if (win->pulse_timer) { g_source_remove(win->pulse_timer); win->pulse_timer = 0; }
    g_clear_pointer(&win->status_last_cwd, g_free);
    g_clear_pointer(&win->status_branch_cache, g_free);
    g_clear_pointer(&win->status_theme_cache, g_free);
    g_clear_pointer(&win->status_published, g_free);
    gboolean other_windows = FALSE;
    if (win->app) {
        for (GList *wl = gtk_application_get_windows(win->app); wl; wl = wl->next) {
            if (wl->data == widget) continue;
            if (g_object_get_data(G_OBJECT(wl->data), "mt-window")) {
                other_windows = TRUE;
                break;
            }
        }
    }
    if (!other_windows) status_clear_if_owner();
    GList *l = win->tabs;
    while (l) {
        MtTab *tab = l->data;
        tab->win = NULL;
        l = l->next;
    }
    g_list_free(win->tabs);
    win->tabs = NULL;
    win->active_tab = NULL;
    win->active_term = NULL;
}

static gboolean window_delete_cb(GtkWidget *widget, GdkEvent *ev, gpointer data) {
    (void)widget; (void)ev; (void)data;
    return FALSE;
}

static guint32 mix_color(guint32 a, guint32 b, double t) {
    guint32 out = 0;
    for (int shift = 16; shift >= 0; shift -= 8) {
        double ca = (a >> shift) & 0xff;
        double cb = (b >> shift) & 0xff;
        guint32 c = (guint32)(ca + (cb - ca) * t + 0.5);
        if (c > 255) c = 255;
        out |= c << shift;
    }
    return out;
}

static const char *hex_color(guint32 c) {
    static char bufs[8][8];
    static int idx = 0;
    char *buf = bufs[idx++ % 8];
    g_snprintf(buf, 8, "#%06x", c & 0xffffff);
    return buf;
}

static const char *rgba_css(guint32 c, double alpha) {
    static char bufs[8][40];
    static int idx = 0;
    char *buf = bufs[idx++ % 8];
    if (alpha < 0.0) alpha = 0.0;
    if (alpha > 1.0) alpha = 1.0;
    g_snprintf(buf, 40, "rgba(%u, %u, %u, %.3f)",
        (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff, alpha);
    return buf;
}

static double linear_channel(guint32 c) {
    double v = c / 255.0;
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static double relative_luminance(guint32 rgb) {
    return 0.2126 * linear_channel((rgb >> 16) & 0xff) +
           0.7152 * linear_channel((rgb >> 8) & 0xff) +
           0.0722 * linear_channel(rgb & 0xff);
}

static guint32 contrast_text(guint32 background, guint32 dark, guint32 light) {
    double lb = relative_luminance(background) + 0.05;
    double ld = relative_luminance(dark) + 0.05;
    double ll = relative_luminance(light) + 0.05;
    double cd = lb > ld ? lb / ld : ld / lb;
    double cl = lb > ll ? lb / ll : ll / lb;
    return cl > cd ? light : dark;
}

static gboolean terminal_glass_enabled(void) {
    GdkScreen *scr = gdk_screen_get_default();
    if (!scr) return FALSE;
    const char *force = g_getenv("ATLAS_TERMINAL_GLASS");
    if (force && force[0] == '1') return TRUE;
    GdkVisual *v = gdk_screen_get_rgba_visual(scr);
    return v && gdk_screen_is_composited(scr);
}

static void install_css(const MtTheme *theme, const MtConfig *cfg) {
    int trans = cfg ? cfg->header_transparency : 0;
    if (trans < 0) trans = 0;
    if (trans > 80) trans = 80;
    gboolean glass = terminal_glass_enabled() && trans > 0;
    double chrome_alpha = glass ? (100.0 - (double)trans) / 100.0 : 1.0;
    guint32 bg = theme->bg, fg = theme->fg, accent = theme->cursor;
    /* Kitty-style accent tab: use the theme's ANSI blue/accent colour with a
     * contrasting foreground so active tabs are clearly readable per theme. */
    guint32 tab_accent = theme->palette[4] ? theme->palette[4] : accent;
    guint32 tab_fg = contrast_text(tab_accent, bg, 0xffffff);
    guint32 tab_inactive = mix_color(bg, tab_accent, 0.16);
    guint32 tab_hover = mix_color(bg, tab_accent, 0.28);
    guint32 header = mix_color(bg, tab_accent, 0.10);
    guint32 border = mix_color(bg, tab_accent, 0.30);
    guint32 hover = mix_color(bg, 0xffffff, 0.08);
    guint32 pressed = mix_color(bg, 0xffffff, 0.16);
    guint32 popbg = mix_color(bg, 0xffffff, 0.05);
    guint32 dimfg = mix_color(fg, bg, 0.48);
    guint32 midfg = mix_color(fg, bg, 0.30);
    guint32 fieldbg = mix_color(bg, 0x000000, 0.32);
    guint32 accent_sel = mix_color(accent, bg, 0.0);

    GString *css = g_string_new(NULL);
#define CSS_LINE(...) g_string_append_printf(css, __VA_ARGS__); g_string_append_c(css, '\n')
    CSS_LINE("window, window.background, notebook, notebook > stack, notebook > stack:not(:only-child), scrolledwindow, viewport { background-color: transparent; }");
    CSS_LINE("notebook { background-color: transparent; }");
    CSS_LINE("notebook > header { background-color: %s; border-bottom: 1px solid %s; box-shadow: none; }", rgba_css(header, chrome_alpha), rgba_css(border, chrome_alpha));
    CSS_LINE("notebook > header.top > tabs { margin: 0; padding: 5px 6px 0 6px; }");
    CSS_LINE("notebook > header.top > tabs > tab { background-color: %s; color: %s; padding: 5px 14px 5px 14px; margin: 0 2px; border: none; border-radius: 8px 8px 0 0; box-shadow: none; outline: none; min-height: 22px; }", rgba_css(tab_inactive, chrome_alpha), hex_color(fg));
    CSS_LINE("notebook > header.top > tabs > tab:hover { background-color: %s; color: %s; }", rgba_css(tab_hover, chrome_alpha), hex_color(fg));
    CSS_LINE("notebook > header.top > tabs > tab:checked { background-color: %s; color: %s; font-weight: bold; box-shadow: none; }", rgba_css(tab_accent, chrome_alpha), hex_color(tab_fg));
    CSS_LINE("notebook > header.top > tabs > tab:checked label { color: %s; }", hex_color(tab_fg));
    CSS_LINE("notebook > header.top > tabs > tab button { min-width: 18px; min-height: 18px; padding: 0; margin-left: 4px; color: %s; opacity: 0; transition: opacity 120ms ease-out; }", hex_color(dimfg));
    CSS_LINE("notebook > header.top > tabs > tab:checked button { color: %s; }", hex_color(tab_fg));
    CSS_LINE("notebook > header.top > tabs > tab:hover button, notebook > header.top > tabs > tab button:hover { opacity: 1; }");
    CSS_LINE("notebook > header.top > tabs > tab button:hover { color: %s; background-color: transparent; box-shadow: none; }", hex_color(theme->palette[1]));
    CSS_LINE("notebook > header.top > tabs > tab:hover button:active { background-color: %s; }", hex_color(pressed));
    CSS_LINE("notebook > stack:not(:only-child) { background-color: transparent; }");
    CSS_LINE("notebook header button, notebook header menubutton > button { background: transparent; border: none; box-shadow: none; color: %s; min-width: 28px; min-height: 28px; padding: 2px 8px; }", hex_color(midfg));
    CSS_LINE("notebook header button:hover, notebook header menubutton > button:hover { background-color: %s; color: %s; }", hex_color(hover), hex_color(accent));
    CSS_LINE("notebook header button:active, notebook header menubutton > button:active { background-color: %s; }", hex_color(pressed));
    CSS_LINE("button.flat, menubutton.flat > button { background: transparent; border: none; box-shadow: none; color: %s; min-width: 28px; min-height: 28px; padding: 2px 8px; }", hex_color(midfg));
    CSS_LINE("button.flat:hover, menubutton.flat > button:hover { background-color: %s; color: %s; }", hex_color(hover), hex_color(accent));
    CSS_LINE("button.flat:active, menubutton.flat > button:active { background-color: %s; }", hex_color(pressed));
    CSS_LINE("popover { background-color: %s; border: 1px solid %s; border-radius: 10px; padding: 4px; }", hex_color(popbg), hex_color(border));
    CSS_LINE("popover label { color: %s; }", hex_color(fg));
    CSS_LINE("popover button { background: transparent; border: none; box-shadow: none; padding: 6px 10px; border-radius: 6px; color: %s; }", hex_color(fg));
    CSS_LINE("popover button:hover { background-color: %s; color: %s; }", hex_color(pressed), hex_color(accent));
    CSS_LINE("popover button:hover label { color: %s; }", hex_color(accent));
    CSS_LINE("popover separator { background-color: %s; }", hex_color(border));
    CSS_LINE("menu, .menu { background-color: %s; border: 1px solid %s; border-radius: 8px; padding: 4px; }", hex_color(popbg), hex_color(border));
    CSS_LINE("menu menuitem { color: %s; padding: 6px 12px; border-radius: 6px; }", hex_color(fg));
    CSS_LINE("menu menuitem label { color: %s; }", hex_color(fg));
    CSS_LINE("menu menuitem:hover { background-color: %s; }", hex_color(pressed));
    CSS_LINE("menu menuitem:hover label { color: %s; }", hex_color(accent));
    CSS_LINE("menu menuitem:disabled label { color: %s; }", hex_color(dimfg));
    CSS_LINE("menu separator { background-color: %s; margin: 4px 6px; }", hex_color(border));
    CSS_LINE("revealer > box { background-color: %s; border-bottom: 1px solid %s; padding: 5px 8px; }", rgba_css(header, chrome_alpha), rgba_css(border, chrome_alpha));
    CSS_LINE("revealer button { background-color: %s; color: %s; border: 1px solid %s; border-radius: 7px; box-shadow: none; padding: 3px 6px; min-height: 20px; }", hex_color(popbg), hex_color(fg), hex_color(border));
    CSS_LINE("revealer button:hover { background-color: %s; color: %s; border-color: %s; }", hex_color(pressed), hex_color(accent), hex_color(accent));
    CSS_LINE("entry.search_entry { background-color: %s; color: %s; border: 1px solid %s; border-radius: 7px; padding: 4px 8px; caret-color: %s; box-shadow: none; }", hex_color(fieldbg), hex_color(fg), hex_color(border), hex_color(accent));
    CSS_LINE("entry.search_entry:focus { border-color: %s; }", hex_color(accent));
    CSS_LINE("entry.search_entry selection { background-color: %s; color: %s; }", hex_color(theme->selection_bg), hex_color(theme->selection_fg));
    CSS_LINE("label.search_count { color: %s; font-size: 90%%; }", hex_color(dimfg));
    CSS_LINE("box.statusline { background-color: %s; border-top: 1px solid %s; padding: 3px 10px; min-height: 22px; }", hex_color(header), hex_color(border));
    CSS_LINE("label.status-cwd { color: %s; font-size: 90%%; }", hex_color(midfg));
    CSS_LINE("label.status-branch { color: %s; font-size: 90%%; }", hex_color(accent));
    CSS_LINE("label.status-meta { color: %s; font-size: 90%%; }", hex_color(dimfg));
    CSS_LINE("label.hud { background-color: %s; color: %s; border: 1px solid %s; border-radius: 999px; padding: 6px 16px; font-weight: 600; }", hex_color(popbg), hex_color(accent), hex_color(border));
#undef CSS_LINE
    (void)accent_sel;
    static GtkCssProvider *provider = NULL;
    if (!provider) {
        provider = gtk_css_provider_new();
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    const char *dump = g_getenv("ATLAS_TERMINAL_DUMP_CSS");
    if (dump && *dump) g_file_set_contents(dump, css->str, (gssize)css->len, NULL);
    gtk_css_provider_load_from_data(provider, css->str, (gssize)css->len, NULL);
    g_string_free(css, TRUE);
}

/* Ask a compositor to blur only the tab header and visible search bar via
 * _KDE_NET_WM_BLUR_BEHIND_REGION. The terminal canvas stays opaque. */
static void update_blur_region(MtWindow *win) {
#ifdef GDK_WINDOWING_X11
    if (!win || !win->window) return;
    GdkWindow *gw = gtk_widget_get_window(win->window);
    if (!gw || !GDK_IS_X11_WINDOW(gw)) return;
    Display *dpy = GDK_WINDOW_XDISPLAY(gw);
    Window xid = GDK_WINDOW_XID(gw);
    Atom atom = XInternAtom(dpy, "_KDE_NET_WM_BLUR_BEHIND_REGION", False);
    if (!atom) return;
    int trans = win->cfg ? win->cfg->header_transparency : 0;
    gboolean hdr = terminal_glass_enabled() && win->cfg &&
                   win->cfg->header_blur && trans > 0;
    unsigned long rects[8];
    int n = 0;
    if (hdr) {
        if (win->notebook && gtk_widget_get_mapped(win->notebook)) {
            GtkNotebook *nb = GTK_NOTEBOOK(win->notebook);
            int cur = gtk_notebook_get_current_page(nb);
            GtkWidget *page = cur >= 0 ? gtk_notebook_get_nth_page(nb, cur)
                                       : NULL;
            int hh = 0, px = 0, py = 0;
            if (page && gtk_widget_translate_coordinates(page, win->notebook,
                                                         0, 0, &px, &py))
                hh = py;
            int nw = gtk_widget_get_allocated_width(win->notebook);
            int x = 0, y = 0;
            if (hh >= 2 && nw >= 2 &&
                gtk_widget_translate_coordinates(win->notebook, win->window,
                                                 0, 0, &x, &y)) {
                rects[n * 4 + 0] = (unsigned long)x;
                rects[n * 4 + 1] = (unsigned long)y;
                rects[n * 4 + 2] = (unsigned long)nw;
                rects[n * 4 + 3] = (unsigned long)hh;
                n++;
            }
        }
        if (win->search_revealer &&
            gtk_widget_get_visible(win->search_revealer) &&
            gtk_widget_get_mapped(win->search_revealer)) {
            int w = gtk_widget_get_allocated_width(win->search_revealer);
            int h = gtk_widget_get_allocated_height(win->search_revealer);
            int x = 0, y = 0;
            if (w >= 2 && h >= 2 &&
                gtk_widget_translate_coordinates(win->search_revealer,
                                                 win->window, 0, 0, &x, &y)) {
                rects[n * 4 + 0] = (unsigned long)x;
                rects[n * 4 + 1] = (unsigned long)y;
                rects[n * 4 + 2] = (unsigned long)w;
                rects[n * 4 + 3] = (unsigned long)h;
                n++;
            }
        }
    }
    if (n <= 0) {
        if (win->blur_region_set) {
            XDeleteProperty(dpy, xid, atom);
            XFlush(dpy);
            win->blur_region_set = FALSE;
        }
        return;
    }
    XChangeProperty(dpy, xid, atom, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)rects, n * 4);
    XFlush(dpy);
    win->blur_region_set = TRUE;
#else
    (void)win;
#endif
}

static gboolean on_window_size_allocate(GtkWidget *widget,
                                        GdkRectangle *allocation,
                                        gpointer data) {
    (void)widget;
    (void)allocation;
    update_blur_region(data);
    return FALSE;
}

static void on_reveal_notify(GObject *obj, GParamSpec *pspec, gpointer data) {
    (void)obj;
    (void)pspec;
    update_blur_region(data);
}


/* ---------- ATLAS statusline, resonance wave and opacity HUD ---------- */

static char *status_short_path(const char *path) {
    if (!path || !*path) return g_strdup("~");
    const char *home = g_get_home_dir();
    char *out = NULL;
    if (home && *home) {
        size_t n = strlen(home);
        if (!strncmp(path, home, n) && (path[n] == '\0' || path[n] == '/')) {
            if (path[n] == '\0') return g_strdup("~");
            out = g_strconcat("~", path + n, NULL);
        }
    }
    if (!out) out = g_strdup(path);
    if (g_utf8_strlen(out, -1) > 46) {
        const char *tail = out + strlen(out);
        const char *cut = tail - 38;
        if (cut > out) {
            const char *slash = strchr(cut, '/');
            if (slash) {
                char *shortened = g_strconcat("…", slash, NULL);
                g_free(out);
                out = shortened;
            }
        }
    }
    return out;
}

static char *status_git_branch(const char *cwd) {
    if (!cwd || !*cwd) return NULL;
    char *dir = g_strdup(cwd);
    for (int depth = 0; depth < 32 && dir && *dir; depth++) {
        char *dotgit = g_build_filename(dir, ".git", NULL);
        char *gitdir = NULL;
        if (g_file_test(dotgit, G_FILE_TEST_IS_DIR)) {
            gitdir = g_strdup(dotgit);
        } else if (g_file_test(dotgit, G_FILE_TEST_EXISTS)) {
            char *contents = NULL;
            if (g_file_get_contents(dotgit, &contents, NULL, NULL)) {
                char *nl = strchr(contents, '\n'); if (nl) *nl = 0;
                if (g_str_has_prefix(contents, "gitdir:")) {
                    const char *p = contents + 7; while (*p == ' ') p++;
                    if (*p) {
                        if (g_path_is_absolute(p)) gitdir = g_strdup(p);
                        else gitdir = g_build_filename(dir, p, NULL);
                    }
                }
                g_free(contents);
            }
        }
        g_free(dotgit);
        if (gitdir) {
            char *head = g_build_filename(gitdir, "HEAD", NULL);
            char *contents = NULL, *branch = NULL;
            if (g_file_get_contents(head, &contents, NULL, NULL)) {
                char *nl = strchr(contents, '\n'); if (nl) *nl = 0;
                if (g_str_has_prefix(contents, "ref: refs/heads/"))
                    branch = g_strdup(contents + strlen("ref: refs/heads/"));
                else if (contents[0])
                    branch = g_strndup(contents, 7);
                g_free(contents);
            }
            g_free(head);
            g_free(gitdir);
            if (branch) { g_free(dir); return branch; }
        }
        char *parent = g_path_get_dirname(dir);
        if (!g_strcmp0(parent, dir)) { g_free(parent); break; }
        g_free(dir);
        dir = parent;
    }
    g_free(dir);
    return NULL;
}

static char *status_theme_label(MtWindow *win) {
    return g_strdup(win && win->cfg && win->cfg->theme_name ? win->cfg->theme_name : "atlas");
}

/* ---------- ATLAS constellation status (contract v1) ----------
 * Publishes <cache>/atlas-terminal/status.json atomically, only when the
 * published fields change, so an idle terminal does no repeated disk I/O. */

static char *atlas_cache_root(void) {
    const char *env = g_getenv("ATLAS_CACHE_DIR");
    if (env && *env) return g_strdup(env);
    env = g_getenv("XDG_CACHE_HOME");
    if (env && *env) return g_strdup(env);
    const char *home = g_getenv("HOME");
    if (!home || !*home) home = g_get_home_dir();
    return g_build_filename(home, ".cache", NULL);
}

static char *atlas_status_path(void) {
    char *cache = atlas_cache_root();
    char *dir = g_build_filename(cache, "atlas-terminal", NULL);
    g_mkdir_with_parents(dir, 0755);
    char *path = g_build_filename(dir, "status.json", NULL);
    g_free(cache);
    g_free(dir);
    return path;
}

static void status_json_escape(GString *out, const char *s) {
    if (!s) s = "";
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': g_string_append(out, "\\\""); break;
        case '\\': g_string_append(out, "\\\\"); break;
        case '\n': g_string_append(out, "\\n"); break;
        case '\r': g_string_append(out, "\\r"); break;
        case '\t': g_string_append(out, "\\t"); break;
        default:
            if (*p < 0x20) g_string_append_printf(out, "\\u%04x", *p);
            else g_string_append_c(out, (char)*p);
        }
    }
}

static guint status_window_count(MtWindow *win) {
    if (!win || !win->app) return 1;
    guint n = 0;
    for (GList *l = gtk_application_get_windows(win->app); l; l = l->next) {
        if (g_object_get_data(G_OBJECT(l->data), "mt-window")) n++;
    }
    return n ? n : 1;
}

static void status_publish(MtWindow *win, const char *cwd, const char *branch,
                           const char *theme, double opacity) {
    if (!win || !cwd) return;
    guint windows = status_window_count(win);
    char *key = g_strdup_printf("%s\n%s\n%s\n%.3f\n%u", cwd, branch ? branch : "",
                                theme ? theme : "", opacity, windows);
    if (g_strcmp0(key, win->status_published) == 0) {
        g_free(key);
        return;
    }
    g_free(win->status_published);
    win->status_published = key;

    GString *js = g_string_new("{\"node\":\"atlas-terminal\",\"contract\":1,\"version\":\"");
    g_string_append(js, APP_VERSION);
    g_string_append_printf(js,
        "\",\"present\":true,\"pid\":%ld,\"updated\":%" G_GINT64_FORMAT
        ",\"windows\":%u,\"cwd\":\"",
        (long)getpid(), g_get_real_time() / G_USEC_PER_SEC, windows);
    status_json_escape(js, cwd);
    g_string_append(js, "\",\"branch\":");
    if (branch && *branch) {
        g_string_append_c(js, '"');
        status_json_escape(js, branch);
        g_string_append_c(js, '"');
    } else {
        g_string_append(js, "null");
    }
    g_string_append(js, ",\"theme\":\"");
    status_json_escape(js, theme && *theme ? theme : "atlas");
    g_string_append_printf(js, "\",\"opacity\":%.3f}\n", opacity);

    char *path = atlas_status_path();
    char *dir = g_path_get_dirname(path);
    char *tmp = g_strdup_printf("%s/.status.json.tmp.%ld", dir, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        int ok = 1;
        size_t off = 0;
        while (off < js->len) {
            ssize_t w = write(fd, js->str + off, js->len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = 0;
                break;
            }
            if (w == 0) { ok = 0; break; }
            off += (size_t)w;
        }
        if (ok && fsync(fd) != 0) ok = 0;
        if (close(fd) != 0) ok = 0;
        if (ok) {
            if (rename(tmp, path) == 0) {
                int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                if (dfd >= 0) { fsync(dfd); close(dfd); }
            } else {
                unlink(tmp);
            }
        } else {
            unlink(tmp);
        }
    }
    g_free(tmp);
    g_free(dir);
    g_free(path);
    g_string_free(js, TRUE);
}

/* Remove the shared file only if this process was its last writer. */
static void status_clear_if_owner(void) {
    char *path = atlas_status_path();
    char *contents = NULL;
    if (g_file_get_contents(path, &contents, NULL, NULL)) {
        char needle[64];
        g_snprintf(needle, sizeof needle, "\"pid\":%ld,", (long)getpid());
        if (strstr(contents, needle)) unlink(path);
        g_free(contents);
    }
    g_free(path);
}

static void statusline_update(MtWindow *win) {
    if (!win || !win->statusline) return;
    if ((!win->active_term || mt_term_is_closed(win->active_term)) && win->active_tab)
        ensure_tab_term_valid(win->active_tab);
    MtTerm *t = win->active_term;
    if (!t || mt_term_is_closed(t)) t = win->active_tab ? win->active_tab->term : NULL;
    char *cwd = (t && !mt_term_is_closed(t)) ? mt_term_cwd(t) : NULL;
    if (!cwd || !*cwd) { g_free(cwd); cwd = g_strdup(g_get_home_dir()); }

    gboolean cwd_changed = g_strcmp0(cwd, win->status_last_cwd) != 0;
    if (cwd_changed) {
        char *shortcwd = status_short_path(cwd);
        if (win->status_cwd) gtk_label_set_text(GTK_LABEL(win->status_cwd), shortcwd);
        g_free(shortcwd);
        g_free(win->status_last_cwd);
        win->status_last_cwd = g_strdup(cwd);
    }

    /* Git and theme probes touch the filesystem; only run them on cwd changes
     * or every fifth tick so the idle statusline stays essentially free. */
    if (cwd_changed || (win->status_tick_n % 5) == 0 || !win->status_theme_cache) {
        char *branch = status_git_branch(cwd);
        if (branch && *branch) {
            if (g_strcmp0(branch, win->status_branch_cache) != 0) {
                g_free(win->status_branch_cache);
                win->status_branch_cache = g_strdup(branch);
                char *b = g_strdup_printf("  ·  %s", branch);
                if (win->status_branch) gtk_label_set_text(GTK_LABEL(win->status_branch), b);
                g_free(b);
            }
            if (win->status_branch) gtk_widget_set_visible(win->status_branch, TRUE);
        } else {
            g_free(win->status_branch_cache);
            win->status_branch_cache = NULL;
            if (win->status_branch) gtk_widget_set_visible(win->status_branch, FALSE);
        }
        g_free(branch);
        g_free(win->status_theme_cache);
        win->status_theme_cache = status_theme_label(win);
    }
    status_publish(win, cwd, win->status_branch_cache,
                   win->status_theme_cache ? win->status_theme_cache : "atlas",
                   win->cfg ? win->cfg->opacity : 1.0);
    g_free(cwd);

    GDateTime *now = g_date_time_new_now_local();
    char *clock = now ? g_date_time_format(now, "%H:%M") : NULL;
    char *meta = g_strdup_printf("%s  ·  %s",
        win->status_theme_cache ? win->status_theme_cache : "atlas", clock ? clock : "");
    if (win->status_meta) {
        const char *cur = gtk_label_get_text(GTK_LABEL(win->status_meta));
        if (g_strcmp0(cur, meta) != 0)
            gtk_label_set_text(GTK_LABEL(win->status_meta), meta);
    }
    g_free(meta);
    g_free(clock);
    if (now) g_date_time_unref(now);
}

static gboolean status_tick(gpointer data) {
    MtWindow *win = data;
    if (!win || !win->statusline) {
        if (win) win->status_timer = 0;
        return G_SOURCE_REMOVE;
    }
    /* Hidden or minimized windows need no label refresh; force a full probe
     * on the first tick after the window is mapped again. */
    if (!win->window || !gtk_widget_get_visible(win->window) ||
        !gtk_widget_get_mapped(win->window)) {
        win->status_tick_n = 4;
        return G_SOURCE_CONTINUE;
    }
    win->status_tick_n++;
    statusline_update(win);
    return G_SOURCE_CONTINUE;
}

static gboolean pulse_draw_cb(GtkWidget *widget, cairo_t *cr, gpointer data) {
    MtWindow *win = data;
    int W = gtk_widget_get_allocated_width(widget);
    int H = gtk_widget_get_allocated_height(widget);
    if (!win || W <= 1 || H <= 1 || !win->cfg) return TRUE;
    const MtTheme *th = &win->cfg->theme;
    guint32 accent = th->cursor;
    guint32 dim = mix_color(th->fg, th->bg, 0.62);
    cairo_set_line_width(cr, 1.0);
    cairo_set_source_rgba(cr,
        ((dim >> 16) & 0xff) / 255.0, ((dim >> 8) & 0xff) / 255.0, (dim & 0xff) / 255.0, 0.50);
    cairo_move_to(cr, 1.0, H / 2.0 + 0.5);
    cairo_line_to(cr, W - 1.0, H / 2.0 + 0.5);
    cairo_stroke(cr);
    if (win->pulse_intensity > 0.01) {
        double fr = ((accent >> 16) & 0xff) / 255.0;
        double fg = ((accent >> 8) & 0xff) / 255.0;
        double fb = (accent & 0xff) / 255.0;
        double amp = 1.2 + 3.0 * win->pulse_intensity;
        cairo_set_source_rgba(cr, fr, fg, fb, 0.35 + 0.65 * win->pulse_intensity);
        cairo_set_line_width(cr, 1.5);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        for (int x = 0; x <= W - 2; x++) {
            double u = (double)x / (double)(W - 2);
            double env = sin(u * G_PI);
            double y = H / 2.0 + env * amp *
                (0.65 * sin(u * 15.0 + win->pulse_phase) + 0.35 * sin(u * 31.0 - win->pulse_phase * 1.7));
            if (x == 0) cairo_move_to(cr, x + 1.0, y);
            else cairo_line_to(cr, x + 1.0, y);
        }
        cairo_stroke(cr);
    }
    return TRUE;
}

static gboolean pulse_tick(gpointer data) {
    MtWindow *win = data;
    if (!win) return G_SOURCE_REMOVE;
    win->pulse_phase += 0.62;
    win->pulse_intensity *= 0.80;
    if (win->pulse_intensity < 0.03) {
        win->pulse_intensity = 0.0;
        win->pulse_timer = 0;
        if (win->pulse_area) gtk_widget_queue_draw(win->pulse_area);
        return G_SOURCE_REMOVE;
    }
    if (win->pulse_area) gtk_widget_queue_draw(win->pulse_area);
    return G_SOURCE_CONTINUE;
}

static void resonance_trigger(MtWindow *win) {
    if (!win || !win->pulse_area) return;
    win->pulse_intensity = 1.0;
    if (!win->pulse_timer) win->pulse_timer = g_timeout_add(40, pulse_tick, win);
}

static gboolean hud_hide_cb(gpointer data) {
    MtWindow *win = data;
    if (!win) return G_SOURCE_REMOVE;
    win->hud_timeout = 0;
    if (win->hud_label) gtk_widget_set_visible(win->hud_label, FALSE);
    return G_SOURCE_REMOVE;
}

static void hud_show(MtWindow *win, const char *text) {
    if (!win || !win->hud_label) return;
    gtk_label_set_text(GTK_LABEL(win->hud_label), text);
    gtk_widget_set_visible(win->hud_label, TRUE);
    if (win->hud_timeout) { g_source_remove(win->hud_timeout); win->hud_timeout = 0; }
    win->hud_timeout = g_timeout_add(1100, hud_hide_cb, win);
}

static void window_adjust_opacity(MtWindow *win, double delta) {
    if (!win || !win->cfg) return;
    /* Up = more opaque (less header transparency), down = more transparent. */
    int step = delta > 0 ? -5 : 5;
    int t = win->cfg->header_transparency + step;
    if (t < 0) t = 0;
    if (t > 80) t = 80;
    if (t == win->cfg->header_transparency) return;
    win->cfg->header_transparency = t;
    win->cfg->opacity = 1.0 - (double)t / 100.0;
    if (win->app) {
        for (GList *l = gtk_application_get_windows(win->app); l; l = l->next) {
            MtWindow *w = g_object_get_data(G_OBJECT(l->data), "mt-window");
            if (!w || !w->cfg) continue;
            w->cfg->header_transparency = t;
            w->cfg->opacity = 1.0 - (double)t / 100.0;
            install_css(&w->cfg->theme, w->cfg);
            update_blur_region(w);
            GList *terms = NULL;
            for (GList *tl = w->tabs; tl; tl = tl->next) {
                MtTab *tab = tl->data;
                if (tab->wrapper) collect_terms_rec(tab->wrapper, &terms);
            }
            for (GList *tl = terms; tl; tl = tl->next) {
                GtkWidget *tw = mt_term_widget(tl->data);
                if (tw) gtk_widget_queue_draw(tw);
            }
            g_list_free(terms);
        }
    }
    char buf[64];
    g_snprintf(buf, sizeof buf, "Header opacity  %d%%", 100 - t);
    hud_show(win, buf);
}

static void window_toggle_statusline(MtWindow *win) {
    if (!win || !win->statusline) return;
    gboolean show = !gtk_widget_get_visible(win->statusline);
    gtk_widget_set_visible(win->statusline, show);
    if (show) statusline_update(win);
}

static GtkWidget *accel_row(const char *label, const char *accel, GCallback cb, gpointer data) {
    GtkWidget *btn = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(btn), GTK_RELIEF_NONE);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 18);
    GtkWidget *l = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(l), 0.0);
    gtk_widget_set_hexpand(l, TRUE);
    GtkWidget *a = gtk_label_new(accel);
    gtk_style_context_add_class(gtk_widget_get_style_context(a), "dim-label");
    gtk_label_set_xalign(GTK_LABEL(a), 1.0);
    gtk_box_pack_start(GTK_BOX(box), l, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), a, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(btn), box);
    g_signal_connect(btn, "clicked", cb, data);
    return btn;
}

extern void mt_build_window_ui(MtWindow *win, const char *cwd);

void mt_build_window_ui(MtWindow *win, const char *cwd) {
    g_object_set_data_full(G_OBJECT(win->window), "mt-window", win, g_free);
    gtk_window_set_application(GTK_WINDOW(win->window), win->app);

    win->notebook = gtk_notebook_new();
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(win->notebook), TRUE);
    gtk_notebook_set_show_border(GTK_NOTEBOOK(win->notebook), FALSE);
    gtk_widget_set_vexpand(win->notebook, TRUE);
    gtk_widget_set_hexpand(win->notebook, TRUE);

    /* search bar */
    win->search_revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(win->search_revealer), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    GtkWidget *sbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    win->search_entry = gtk_entry_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(win->search_entry), "search_entry");
    gtk_entry_set_placeholder_text(GTK_ENTRY(win->search_entry), "Search scrollback…");
    gtk_widget_set_hexpand(win->search_entry, TRUE);
    g_signal_connect(win->search_entry, "changed", G_CALLBACK(search_changed), win);
    g_signal_connect(win->search_entry, "key-press-event", G_CALLBACK(search_key_press), win);
    win->search_label = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(win->search_label), "search_count");
    GtkWidget *prev = gtk_button_new_from_icon_name("go-up-symbolic", GTK_ICON_SIZE_BUTTON);
    GtkWidget *next = gtk_button_new_from_icon_name("go-down-symbolic", GTK_ICON_SIZE_BUTTON);
    GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(prev, "Previous match (Shift+Enter)");
    gtk_widget_set_tooltip_text(next, "Next match (Enter)");
    gtk_widget_set_tooltip_text(close, "Close search (Esc)");
    g_signal_connect(prev, "clicked", G_CALLBACK(search_prev_clicked), win);
    g_signal_connect(next, "clicked", G_CALLBACK(search_step_clicked), win);
    g_signal_connect(close, "clicked", G_CALLBACK(search_close_clicked), win);
    gtk_box_pack_start(GTK_BOX(sbox), win->search_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(sbox), win->search_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sbox), prev, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sbox), next, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sbox), close, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(win->search_revealer), sbox);
    gtk_revealer_set_reveal_child(GTK_REVEALER(win->search_revealer), FALSE);
    g_signal_connect(win->search_revealer, "notify::reveal-child",
                     G_CALLBACK(on_reveal_notify), win);
    g_signal_connect(win->search_revealer, "notify::child-revealed",
                     G_CALLBACK(on_reveal_notify), win);

    gtk_box_pack_start(GTK_BOX(win->vbox), win->search_revealer, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(win->vbox), win->notebook, TRUE, TRUE, 0);

    /* ATLAS statusline */
    win->statusline = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(win->statusline), "statusline");
    win->pulse_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(win->pulse_area, 58, 12);
    gtk_widget_set_valign(win->pulse_area, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(win->pulse_area, "ATLAS resonance — brightens while the terminal is active");
    g_signal_connect(win->pulse_area, "draw", G_CALLBACK(pulse_draw_cb), win);
    win->status_cwd = gtk_label_new("~");
    gtk_style_context_add_class(gtk_widget_get_style_context(win->status_cwd), "status-cwd");
    gtk_label_set_xalign(GTK_LABEL(win->status_cwd), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(win->status_cwd), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(win->status_cwd), 42);
    win->status_branch = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(win->status_branch), "status-branch");
    gtk_label_set_xalign(GTK_LABEL(win->status_branch), 0.0);
    win->status_meta = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(win->status_meta), "status-meta");
    gtk_label_set_xalign(GTK_LABEL(win->status_meta), 1.0);
    gtk_widget_set_hexpand(win->status_meta, TRUE);
    gtk_box_pack_start(GTK_BOX(win->statusline), win->pulse_area, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(win->statusline), win->status_cwd, FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(win->statusline), win->status_branch, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(win->statusline), win->status_meta, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(win->vbox), win->statusline, FALSE, FALSE, 0);
    gtk_widget_show_all(win->statusline);
    gtk_widget_set_visible(win->statusline, win->cfg->statusline ? TRUE : FALSE);

    /* floating opacity HUD over the terminal */
    if (win->overlay) {
        win->hud_label = gtk_label_new("");
        gtk_style_context_add_class(gtk_widget_get_style_context(win->hud_label), "hud");
        gtk_widget_set_halign(win->hud_label, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(win->hud_label, GTK_ALIGN_END);
        gtk_widget_set_margin_bottom(win->hud_label, 44);
        gtk_widget_set_can_focus(win->hud_label, FALSE);
        gtk_overlay_add_overlay(GTK_OVERLAY(win->overlay), win->hud_label);
        gtk_widget_show(win->hud_label);
        gtk_widget_set_visible(win->hud_label, FALSE);
    }

    /* new tab button as notebook action widget */
    GtkWidget *new_tab_btn = gtk_button_new_from_icon_name("list-add-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_button_set_relief(GTK_BUTTON(new_tab_btn), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(new_tab_btn, "New tab (Ctrl+Shift+T)");
    gtk_style_context_add_class(gtk_widget_get_style_context(new_tab_btn), "flat");
    g_signal_connect(new_tab_btn, "clicked", G_CALLBACK(menu_new_tab), win);

    /* menu button with popover */
    GtkWidget *menu_btn = gtk_menu_button_new();
    gtk_button_set_image(GTK_BUTTON(menu_btn), gtk_image_new_from_icon_name("open-menu-symbolic", GTK_ICON_SIZE_BUTTON));
    gtk_widget_set_tooltip_text(menu_btn, "Menu");
    gtk_style_context_add_class(gtk_widget_get_style_context(menu_btn), "flat");
    GtkWidget *pop = gtk_popover_new(menu_btn);
    GtkWidget *pbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_container_set_border_width(GTK_CONTAINER(pbox), 4);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("New tab", "Ctrl+Shift+T", G_CALLBACK(menu_new_tab), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("New window", "Ctrl+Shift+N", G_CALLBACK(menu_new_window), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Split right", "Ctrl+Shift+D", G_CALLBACK(menu_split_right), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Split down", "Ctrl+Shift+E", G_CALLBACK(menu_split_down), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Close pane", "Ctrl+Shift+W", G_CALLBACK(menu_close_pane), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Close tab", "", G_CALLBACK(menu_close_tab), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Copy", "Ctrl+Shift+C", G_CALLBACK(menu_copy), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Paste", "Ctrl+Shift+V", G_CALLBACK(menu_paste), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Select all & copy", "Ctrl+Shift+A", G_CALLBACK(menu_select_all_copy), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Find", "Ctrl+Shift+F", G_CALLBACK(menu_find), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Clear scrollback", "Ctrl+Shift+K", G_CALLBACK(menu_clear_scrollback), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Zoom in", "Ctrl+Shift++", G_CALLBACK(menu_zoom_in), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Zoom out", "Ctrl+Shift+−", G_CALLBACK(menu_zoom_out), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Reset zoom", "Ctrl+Shift+0", G_CALLBACK(menu_zoom_reset), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("More opaque", "Ctrl+Shift+↑", G_CALLBACK(menu_more_opaque), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("More transparent", "Ctrl+Shift+↓", G_CALLBACK(menu_more_transparent), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Toggle statusline", "Ctrl+Shift+B", G_CALLBACK(menu_toggle_statusline), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 4);
    {
        GtkWidget *theme_hdr = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(theme_hdr), "<b>Theme</b>");
        gtk_widget_set_halign(theme_hdr, GTK_ALIGN_START);
        gtk_widget_set_margin_start(theme_hdr, 8);
        gtk_widget_set_margin_top(theme_hdr, 3);
        gtk_box_pack_start(GTK_BOX(pbox), theme_hdr, FALSE, FALSE, 0);
        for (int i = 0; i < THEME_COUNT; i++) {
            GtkWidget *tb = gtk_button_new_with_label(THEME_NAMES[i]);
            gtk_button_set_relief(GTK_BUTTON(tb), GTK_RELIEF_NONE);
            gtk_widget_set_halign(tb, GTK_ALIGN_START);
            gtk_widget_set_margin_start(tb, 8);
            g_object_set_data(G_OBJECT(tb), "theme-name", (gpointer)THEME_NAMES[i]);
            g_signal_connect(tb, "clicked", G_CALLBACK(menu_theme_selected), win);
            gtk_box_pack_start(GTK_BOX(pbox), tb, FALSE, FALSE, 0);
            win->theme_buttons[i] = tb;
        }
        update_theme_menu_labels(win);
    }
    gtk_box_pack_start(GTK_BOX(pbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Reload config", "", G_CALLBACK(menu_reload_config), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Fullscreen", "F11", G_CALLBACK(menu_fullscreen), win), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pbox), accel_row("Quit", "Ctrl+Shift+Q", G_CALLBACK(menu_quit), win), FALSE, FALSE, 0);
    GtkWidget *pscroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(pscroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(pscroll), TRUE);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(pscroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(pscroll), 420);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(pscroll), 270);
    gtk_widget_set_vexpand(pscroll, FALSE);
    gtk_container_add(GTK_CONTAINER(pscroll), pbox);
    gtk_container_add(GTK_CONTAINER(pop), pscroll);
    gtk_widget_show_all(pscroll);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu_btn), pop);
    win->menu_button = menu_btn;

    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_pack_start(GTK_BOX(actions), new_tab_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(actions), menu_btn, FALSE, FALSE, 0);
    gtk_widget_show_all(actions);
    gtk_notebook_set_action_widget(GTK_NOTEBOOK(win->notebook), actions, GTK_PACK_END);

    g_signal_connect(win->notebook, "switch-page", G_CALLBACK(switch_page_cb), win);
    g_signal_connect(win->notebook, "button-press-event", G_CALLBACK(notebook_press_cb), win);
    g_signal_connect(win->window, "key-press-event", G_CALLBACK(window_key_press), win);
    g_signal_connect(win->window, "destroy", G_CALLBACK(window_destroy_cb), win);
    g_signal_connect(win->window, "delete-event", G_CALLBACK(window_delete_cb), win);

    gtk_revealer_set_reveal_child(GTK_REVEALER(win->search_revealer), FALSE);
    gtk_widget_show_all(win->vbox);

    window_new_tab(win, cwd, NULL, TRUE);
    statusline_update(win);
    if (!win->status_timer) win->status_timer = g_timeout_add(1000, status_tick, win);
    gtk_widget_show_all(win->window);
    if (win->statusline) gtk_widget_set_visible(win->statusline, win->cfg->statusline ? TRUE : FALSE);
    if (win->hud_label) gtk_widget_set_visible(win->hud_label, FALSE);
    gtk_widget_grab_focus(win->active_term ? mt_term_widget(win->active_term) : win->notebook);
}

static MtWindow *create_window(GtkApplication *app, MtConfig *cfg, const char *cwd, char **argv) {
    MtWindow *win = g_new0(MtWindow, 1);
    win->app = app;
    win->cfg = cfg;
    win->window = gtk_application_window_new(app);
    gtk_widget_set_app_paintable(win->window, TRUE);
    GdkScreen *screen = gtk_widget_get_screen(win->window);
    GdkVisual *visual = gdk_screen_get_rgba_visual(screen);
    if (visual && (gdk_screen_is_composited(screen) || terminal_glass_enabled()))
        gtk_widget_set_visual(win->window, visual);
    g_object_set_data(G_OBJECT(win->window), "mt-window", win);
    gtk_window_set_title(GTK_WINDOW(win->window), "ATLAS-Terminal");
    gtk_window_set_default_size(GTK_WINDOW(win->window), cfg->window_width, cfg->window_height);
    gtk_window_set_icon_name(GTK_WINDOW(win->window), "atlas-terminal");
    win->vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    window_attach_overlay(win);
    mt_build_window_ui(win, cwd);
    g_signal_connect(win->window, "size-allocate",
                     G_CALLBACK(on_window_size_allocate), win);
    return win;
}

/* ---------- app ---------- */

typedef struct {
    char *cwd;
    char **argv; /* command override */
    gboolean version;
    gboolean help;
    double font_size;
    char *theme;
    char *config_path;
} CliOptions;

static gboolean app_activate(GtkApplication *app, gpointer user_data) {
    CliOptions *opt = user_data;
    MtConfig *cfg = mt_config_load_from(opt->config_path);
    if (opt->font_size > 0) cfg->font_size = opt->font_size;
    if (opt->theme && *opt->theme) {
        g_free(cfg->theme_name);
        cfg->theme_name = g_strdup(opt->theme);
        cfg->theme = *mt_theme_lookup(cfg->theme_name);
    }
    install_css(&cfg->theme, cfg);
    char *cwd = opt->cwd ? g_strdup(opt->cwd) : NULL;
    if (cwd) {
        char *expanded = g_canonicalize_filename(cwd, NULL);
        g_free(cwd);
        cwd = expanded;
    }
    MtWindow *win = create_window(app, cfg, cwd, opt->argv);
    if (!win) return TRUE;
    if (opt->argv && opt->argv[0]) {
        /* replace the default shell with requested command in first tab */
        MtTab *tab = win->active_tab;
        if (tab && tab->term) {
            MtTerm *old = tab->term;
            MtTermCallbacks cbs = make_term_callbacks(tab);
            MtTerm *nt = mt_term_new(cfg, cwd, opt->argv, &cbs);
            GtkWidget *nw = mt_term_widget(nt);
            GtkWidget *ow = mt_term_widget(old);
            GtkWidget *parent = gtk_widget_get_parent(ow);
            tab->term = nt;
            tab->root = nw;
            win->active_term = nt;
            if (parent) {
                gtk_box_pack_start(GTK_BOX(parent), nw, TRUE, TRUE, 0);
                gtk_widget_show(nw);
                gtk_container_remove(GTK_CONTAINER(parent), ow);
                gtk_widget_grab_focus(nw);
            }
        }
    }
    g_free(cwd);
    return TRUE;
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    CliOptions opt = {0};
    char **cmd = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--version") || !strcmp(a, "-v")) { opt.version = TRUE; }
        else if (!strcmp(a, "--help") || !strcmp(a, "-h")) { opt.help = TRUE; }
        else if (!strcmp(a, "--directory") || !strcmp(a, "-d")) {
            if (i + 1 < argc) { g_free(opt.cwd); opt.cwd = g_strdup(argv[++i]); }
        } else if (!g_str_has_prefix(a, "-") && strchr(a, '/') && !opt.cwd) {
            opt.cwd = g_strdup(a);
        } else if (!strcmp(a, "--font-size")) {
            if (i + 1 < argc) opt.font_size = atof(argv[++i]);
        } else if (!strcmp(a, "--theme")) {
            if (i + 1 < argc) { g_free(opt.theme); opt.theme = g_strdup(argv[++i]); }
        } else if (!strcmp(a, "--config") || !strcmp(a, "-c")) {
            if (i + 1 < argc) { g_free(opt.config_path); opt.config_path = g_strdup(argv[++i]); }
        } else if (!strcmp(a, "-e") || !strcmp(a, "--")) {
            if (i + 1 < argc) {
                cmd = &argv[i + 1];
            }
            break;
        } else if (!strcmp(a, "--")) {
            break;
        } else if (!g_str_has_prefix(a, "-")) {
            g_free(opt.cwd);
            opt.cwd = g_strdup(a);
        }
    }
    opt.argv = cmd;
    if (opt.version) {
        printf("ATLAS-Terminal %s\n", APP_VERSION);
        return 0;
    }
    if (opt.help) {
        printf("ATLAS-Terminal %s — a lightweight kitty-inspired terminal emulator\n\n"
               "Usage: atlas-terminal [OPTIONS] [DIRECTORY] [-- COMMAND [ARGS...]]\n\n"
               "Options:\n"
               "  -d, --directory DIR   Start in DIR\n"
               "  --theme NAME          atlas, dracula, catppuccin, nord, gruvbox\n"
               "  -c, --config FILE     Use FILE instead of ~/.config/atlas-terminal/atlas-terminal.conf\n"
               "  --font-size SIZE      Override font size for this run\n"
               "  -e, -- COMMAND ARGS   Run COMMAND instead of the default shell\n"
               "  -v, --version         Print version\n"
               "  -h, --help            Show this help\n\n"
               "Shortcuts:\n"
               "  Ctrl+Shift+T/W        New tab / close pane\n"
               "  Ctrl+Shift+D/E        Split right / split down\n"
               "  Ctrl+Shift+C/V        Copy / paste\n"
               "  Ctrl+Shift+A          Select all & copy\n"
               "  Ctrl+Shift+F          Find in scrollback\n"
               "  Ctrl+Shift++/-/0      Zoom in / out / reset\n"
               "  Ctrl+Shift+Up/Down    Opacity up / down (live HUD)\n"
               "  Ctrl+Shift+B          Toggle statusline\n"
               "  Ctrl+PageUp/PageDown  Switch tabs\n"
               "  Alt+1..9              Jump to tab\n"
               "  Shift+PageUp/PageDown Scroll history\n"
               "  F11                   Fullscreen\n", APP_VERSION);
        return 0;
    }
    GtkApplication *app = gtk_application_new(APP_ID, G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(app_activate), &opt);
    int status = g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    g_free(opt.cwd);
    g_free(opt.theme);
    g_free(opt.config_path);
    return status;
}
