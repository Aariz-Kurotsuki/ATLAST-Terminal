#ifndef MT_CONFIG_H
#define MT_CONFIG_H

#include <glib.h>

typedef struct {
    guint32 fg, bg;
    guint32 cursor, cursor_text;
    guint32 selection_bg, selection_fg;
    guint32 palette[16];
} MtTheme;

typedef struct {
    char *font_family;
    double font_size;
    int scrollback;
    int padding;
    char *shell;
    char *theme_name;
    char *cursor_shape;
    gboolean cursor_blink;
    gboolean cursor_trail;     /* smooth fading cursor trail */
    gboolean copy_on_select;
    int scroll_lines;          /* lines per wheel tick */
    int bell;                  /* 0 off, 1 audible, 2 visual */
    gboolean hide_single_tab;  /* hide tab bar when only one tab */
    int window_width;
    int window_height;
    double opacity;            /* legacy whole-window key; mirrors header opacity */
    int header_transparency;   /* percent 0..80 for title/tab chrome only */
    gboolean header_blur;      /* ask compositor to blur behind header chrome */
    gboolean statusline;       /* built-in statusline + resonance wave */
    char *word_chars;          /* extra characters treated as part of a word */
    MtTheme theme;
} MtConfig;

MtConfig *mt_config_load(void);
MtConfig *mt_config_load_from(const char *path);
const char *mt_config_default_path(void);
void mt_config_free(MtConfig *cfg);
const MtTheme *mt_theme_lookup(const char *name);
gboolean mt_config_save_theme(const char *theme_name);

#endif
