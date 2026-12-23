#ifndef MT_TERMVIEW_H
#define MT_TERMVIEW_H

#include <gtk/gtk.h>
#include "config.h"

typedef struct MtTerm MtTerm;

typedef struct {
    void (*on_title)(MtTerm *term, gpointer user_data);
    void (*on_exit)(MtTerm *term, gpointer user_data);
    void (*on_bell)(MtTerm *term, gpointer user_data);
    void (*on_focus)(MtTerm *term, gpointer user_data);
    void (*on_cwd)(MtTerm *term, gpointer user_data);
    void (*on_activity)(MtTerm *term, gpointer user_data);
    void (*on_copy)(MtTerm *term, gpointer user_data);
    gpointer user_data;
} MtTermCallbacks;

MtTerm *mt_term_new(MtConfig *cfg, const char *cwd, char **argv, MtTermCallbacks *callbacks);
GtkWidget *mt_term_widget(MtTerm *term);
GtkWidget *mt_term_root(MtTerm *term);
void mt_term_close(MtTerm *term);
const char *mt_term_title(MtTerm *term);
char *mt_term_cwd(MtTerm *term);
void mt_term_focus(MtTerm *term);
void mt_term_copy(MtTerm *term);
void mt_term_paste(MtTerm *term);
void mt_term_select_all(MtTerm *term);
void mt_term_clear_scrollback(MtTerm *term);
void mt_term_reset(MtTerm *term);
void mt_term_apply_config(MtTerm *term);
void mt_term_zoom(MtTerm *term, double delta);
void mt_term_zoom_reset(MtTerm *term);
void mt_term_flash(MtTerm *term);
void mt_term_set_font_size(MtTerm *term, double size);
double mt_term_font_size(MtTerm *term);
gboolean mt_term_search_set(MtTerm *term, const char *query);
gboolean mt_term_search_step(MtTerm *term, gboolean forward);
int mt_term_search_count(MtTerm *term);
int mt_term_search_index(MtTerm *term);
void mt_term_search_clear(MtTerm *term);
gboolean mt_term_is_closed(MtTerm *term);

#endif
