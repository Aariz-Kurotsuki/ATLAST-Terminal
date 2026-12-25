#define _GNU_SOURCE
#include "config.h"
#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>

static const MtTheme THEME_ATLAS = {
    .fg = 0xf3e7d3, .bg = 0x1c1814,
    .cursor = 0xffb454, .cursor_text = 0x1c1814,
    .selection_bg = 0x54412c, .selection_fg = 0xfff4e0,
    .palette = {
        0x2a221b, 0xe05c4b, 0x9ecb6a, 0xf2b14c,
        0x6fa8dc, 0xc98bd6, 0x62c3c1, 0xd8c8b4,
        0x5a4a3c, 0xff6b5a, 0xb4e07d, 0xffc96b,
        0x8cbcff, 0xe0a6ef, 0x7adbd8, 0xfff4e0
    }
};

static const MtTheme THEME_DRACULA = {
    .fg = 0xf8f8f2, .bg = 0x282a36,
    .cursor = 0xf8f8f2, .cursor_text = 0x282a36,
    .selection_bg = 0x44475a, .selection_fg = 0xf8f8f2,
    .palette = {
        0x21222c, 0xff5555, 0x50fa7b, 0xf1fa8c,
        0xbd93f9, 0xff79c6, 0x8be9fd, 0xf8f8f2,
        0x6272a4, 0xff6e6e, 0x69ff94, 0xffffa5,
        0xd6acff, 0xff92df, 0xa4ffff, 0xffffff
    }
};

static const MtTheme THEME_CATPPUCCIN = {
    .fg = 0xcdd6f4, .bg = 0x1e1e2e,
    .cursor = 0xf5e0dc, .cursor_text = 0x1e1e2e,
    .selection_bg = 0x45475a, .selection_fg = 0xcdd6f4,
    .palette = {
        0x45475a, 0xf38ba8, 0xa6e3a1, 0xf9e2af,
        0x89b4fa, 0xf5c2e7, 0x94e2d5, 0xbac2de,
        0x585b70, 0xf38ba8, 0xa6e3a1, 0xf9e2af,
        0x89b4fa, 0xf5c2e7, 0x94e2d5, 0xa6adc8
    }
};

static const MtTheme THEME_NORD = {
    .fg = 0xd8dee9, .bg = 0x2e3440,
    .cursor = 0xd8dee9, .cursor_text = 0x2e3440,
    .selection_bg = 0x434c5e, .selection_fg = 0xeceff4,
    .palette = {
        0x3b4252, 0xbf616a, 0xa3be8c, 0xebcb8b,
        0x81a1c1, 0xb48ead, 0x88c0d0, 0xe5e9f0,
        0x4c566a, 0xbf616a, 0xa3be8c, 0xebcb8b,
        0x81a1c1, 0xb48ead, 0x8fbcbb, 0xeceff4
    }
};

static const MtTheme THEME_GRUVBOX = {
    .fg = 0xebdbb2, .bg = 0x282828,
    .cursor = 0xfe8019, .cursor_text = 0x282828,
    .selection_bg = 0x504945, .selection_fg = 0xfbf1c7,
    .palette = {
        0x282828, 0xcc241d, 0x98971a, 0xd79921,
        0x458588, 0xb16286, 0x689d6a, 0xa89984,
        0x928374, 0xfb4934, 0xb8bb26, 0xfabd2f,
        0x83a598, 0xd3869b, 0x8ec07c, 0xebdbb2
    }
};

const MtTheme *mt_theme_lookup(const char *name) {
    if (!name) return &THEME_ATLAS;
    if (!g_ascii_strcasecmp(name, "atlas")) return &THEME_ATLAS;
    if (!g_ascii_strcasecmp(name, "dracula")) return &THEME_DRACULA;
    if (!g_ascii_strcasecmp(name, "catppuccin") || !g_ascii_strcasecmp(name, "catppuccin-mocha")) return &THEME_CATPPUCCIN;
    if (!g_ascii_strcasecmp(name, "nord")) return &THEME_NORD;
    if (!g_ascii_strcasecmp(name, "gruvbox") || !g_ascii_strcasecmp(name, "gruvbox-dark")) return &THEME_GRUVBOX;
    return &THEME_ATLAS;
}

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

static gboolean parse_hex_color(const char *v, guint32 *out) {
    if (!v || !*v) return FALSE;
    if (*v == '#') v++;
    gsize len = strlen(v);
    if (len != 6 && len != 3) return FALSE;
    for (gsize i = 0; i < len; i++) {
        if (!isxdigit((unsigned char)v[i])) return FALSE;
    }
    char *end = NULL;
    unsigned long val = strtoul(v, &end, 16);
    if (!end || *end) return FALSE;
    if (len == 3) {
        unsigned long r = (val >> 8) & 0xf, g = (val >> 4) & 0xf, b = val & 0xf;
        val = (r * 17 << 16) | (g * 17 << 8) | (b * 17);
    }
    *out = (guint32)(val & 0xffffff);
    return TRUE;
}

static gboolean parse_bool(const char *v, gboolean fallback) {
    if (!v) return fallback;
    if (!g_ascii_strcasecmp(v, "true") || !g_ascii_strcasecmp(v, "yes") || !strcmp(v, "1") || !g_ascii_strcasecmp(v, "on")) return TRUE;
    if (!g_ascii_strcasecmp(v, "false") || !g_ascii_strcasecmp(v, "no") || !strcmp(v, "0") || !g_ascii_strcasecmp(v, "off")) return FALSE;
    return fallback;
}

const char *mt_config_default_path(void) {
    static char *cached = NULL;
    if (!cached) cached = g_build_filename(g_get_user_config_dir(), "atlas-terminal", "atlas-terminal.conf", NULL);
    return cached;
}

MtConfig *mt_config_load(void) {
    const char *env = g_getenv("ATLAS_CONFIG");
    if (!env || !*env) env = g_getenv("MT_CONFIG");
    return mt_config_load_from(env && *env ? env : NULL);
}

MtConfig *mt_config_load_from(const char *path) {
    MtConfig *cfg = g_new0(MtConfig, 1);
    const char *env_shell = g_getenv("SHELL");
    cfg->font_family = g_strdup("Noto Sans Mono");
    cfg->font_size = 11.0;
    cfg->scrollback = 5000;
    cfg->padding = 10;
    cfg->shell = g_strdup(env_shell && *env_shell ? env_shell : "/bin/bash");
    cfg->theme_name = g_strdup("atlas");
    cfg->cursor_shape = g_strdup("block");
    cfg->cursor_blink = TRUE;
    cfg->cursor_trail = TRUE;
    cfg->copy_on_select = TRUE;
    cfg->scroll_lines = 3;
    cfg->bell = 1;
    cfg->hide_single_tab = FALSE;
    cfg->window_width = 920;
    cfg->window_height = 620;
    cfg->opacity = 0.70;
    cfg->header_transparency = 30;
    cfg->header_blur = TRUE;
    cfg->statusline = TRUE;

    gboolean has_header_trans = FALSE, has_legacy_opacity = FALSE;
    int legacy_transparency = 0;
    gboolean has_bg = FALSE, has_fg = FALSE, has_cursor = FALSE, has_sel_bg = FALSE, has_sel_fg = FALSE;
    guint32 ov_bg = 0, ov_fg = 0, ov_cursor = 0, ov_sel_bg = 0, ov_sel_fg = 0;
    char *config_file = NULL;
    if (path && *path) config_file = g_strdup(path);
    else if (g_getenv("ATLAS_CONFIG") && *g_getenv("ATLAS_CONFIG")) config_file = g_strdup(g_getenv("ATLAS_CONFIG"));
    else if (g_getenv("MT_CONFIG") && *g_getenv("MT_CONFIG")) config_file = g_strdup(g_getenv("MT_CONFIG"));
    else config_file = g_strdup(mt_config_default_path());
    char *contents = NULL;
    if (config_file && g_file_get_contents(config_file, &contents, NULL, NULL)) {
        char **lines = g_strsplit(contents, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *line = trim(lines[i]);
            if (!*line || *line == '#') continue;
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = 0;
            char *key = trim(line);
            char *val = trim(eq + 1);
            if (!g_ascii_strcasecmp(key, "font_family") && *val) {
                g_free(cfg->font_family); cfg->font_family = g_strdup(val);
            } else if (!g_ascii_strcasecmp(key, "font_size")) {
                double d = atof(val); if (d >= 5 && d <= 42) cfg->font_size = d;
            } else if (!g_ascii_strcasecmp(key, "scrollback")) {
                long n = atol(val); if (n >= 0) cfg->scrollback = (int)MIN(n, 50000);
            } else if (!g_ascii_strcasecmp(key, "padding")) {
                long n = atol(val); if (n >= 0 && n <= 64) cfg->padding = (int)n;
            } else if (!g_ascii_strcasecmp(key, "shell") && *val) {
                g_free(cfg->shell); cfg->shell = g_strdup(val);
            } else if (!g_ascii_strcasecmp(key, "theme") && *val) {
                g_free(cfg->theme_name); cfg->theme_name = g_strdup(val);
            } else if (!g_ascii_strcasecmp(key, "cursor_shape") && *val) {
                g_free(cfg->cursor_shape); cfg->cursor_shape = g_strdup(val);
            } else if (!g_ascii_strcasecmp(key, "cursor_blink")) {
                cfg->cursor_blink = parse_bool(val, cfg->cursor_blink);
            } else if (!g_ascii_strcasecmp(key, "cursor_trail")) {
                cfg->cursor_trail = parse_bool(val, cfg->cursor_trail);
            } else if (!g_ascii_strcasecmp(key, "copy_on_select")) {
                cfg->copy_on_select = parse_bool(val, cfg->copy_on_select);
            } else if (!g_ascii_strcasecmp(key, "scroll_lines")) {
                int n = atoi(val); if (n >= 1 && n <= 50) cfg->scroll_lines = n;
            } else if (!g_ascii_strcasecmp(key, "bell")) {
                if (!g_ascii_strcasecmp(val, "off") || !g_ascii_strcasecmp(val, "none") || !strcmp(val, "0")) cfg->bell = 0;
                else if (!g_ascii_strcasecmp(val, "audible") || !g_ascii_strcasecmp(val, "beep")) cfg->bell = 1;
                else if (!g_ascii_strcasecmp(val, "visual") || !g_ascii_strcasecmp(val, "flash")) cfg->bell = 2;
            } else if (!g_ascii_strcasecmp(key, "hide_single_tab")) {
                cfg->hide_single_tab = parse_bool(val, cfg->hide_single_tab);
            } else if (!g_ascii_strcasecmp(key, "statusline") || !g_ascii_strcasecmp(key, "status_bar")) {
                cfg->statusline = parse_bool(val, cfg->statusline);
            } else if (!g_ascii_strcasecmp(key, "window_width")) {
                int n = atoi(val); if (n >= 320 && n <= 7680) cfg->window_width = n;
            } else if (!g_ascii_strcasecmp(key, "window_height")) {
                int n = atoi(val); if (n >= 200 && n <= 4320) cfg->window_height = n;
            } else if (!g_ascii_strcasecmp(key, "header_transparency") && *val) {
                char *end = NULL;
                long n = strtol(val, &end, 10);
                if (end != val) {
                    if (*end == '%') end++;
                    if (*end == 0) {
                        if (n < 0) n = 0;
                        if (n > 80) n = 80;
                        cfg->header_transparency = (int)n;
                        has_header_trans = TRUE;
                    }
                }
            } else if (!g_ascii_strcasecmp(key, "header_blur")) {
                cfg->header_blur = parse_bool(val, cfg->header_blur);
            } else if ((!g_ascii_strcasecmp(key, "opacity") || !g_ascii_strcasecmp(key, "alpha")) && *val) {
                double d = atof(val);
                if (d > 1.0 && d <= 100.0) d /= 100.0;
                if (d >= 0.15 && d <= 1.0) {
                    cfg->opacity = d;
                    has_legacy_opacity = TRUE;
                    legacy_transparency = (int)((1.0 - d) * 100.0 + 0.5);
                }
            } else if (!g_ascii_strcasecmp(key, "word_chars")) {
                g_free(cfg->word_chars); cfg->word_chars = g_strdup(val);
            } else if ((!g_ascii_strcasecmp(key, "background") || !g_ascii_strcasecmp(key, "bg")) && *val) {
                guint32 c; if (parse_hex_color(val, &c)) { has_bg = TRUE; ov_bg = c; }
            } else if ((!g_ascii_strcasecmp(key, "foreground") || !g_ascii_strcasecmp(key, "fg")) && *val) {
                guint32 c; if (parse_hex_color(val, &c)) { has_fg = TRUE; ov_fg = c; }
            } else if (!g_ascii_strcasecmp(key, "cursor_color") && *val) {
                guint32 c; if (parse_hex_color(val, &c)) { has_cursor = TRUE; ov_cursor = c; }
            } else if (!g_ascii_strcasecmp(key, "selection_background") && *val) {
                guint32 c; if (parse_hex_color(val, &c)) { has_sel_bg = TRUE; ov_sel_bg = c; }
            } else if (!g_ascii_strcasecmp(key, "selection_foreground") && *val) {
                guint32 c; if (parse_hex_color(val, &c)) { has_sel_fg = TRUE; ov_sel_fg = c; }
            }
        }
        g_strfreev(lines);
        g_free(contents);
    }
    g_free(config_file);
    if (!has_header_trans && has_legacy_opacity) {
        int t = legacy_transparency;
        if (t < 0) t = 0;
        if (t > 80) t = 80;
        cfg->header_transparency = t;
    }
    cfg->opacity = 1.0 - (double)cfg->header_transparency / 100.0;
    cfg->theme = *mt_theme_lookup(cfg->theme_name);
    if (has_bg) cfg->theme.bg = ov_bg;
    if (has_fg) cfg->theme.fg = ov_fg;
    if (has_cursor) cfg->theme.cursor = ov_cursor;
    if (has_sel_bg) cfg->theme.selection_bg = ov_sel_bg;
    if (has_sel_fg) cfg->theme.selection_fg = ov_sel_fg;
    return cfg;
}

void mt_config_free(MtConfig *cfg) {
    if (!cfg) return;
    g_free(cfg->font_family);
    g_free(cfg->shell);
    g_free(cfg->theme_name);
    g_free(cfg->cursor_shape);
    g_free(cfg->word_chars);
    g_free(cfg);
}

/* Update only the `theme` key in the terminal's own config, atomically. */
gboolean mt_config_save_theme(const char *theme_name) {
    if (!theme_name || !*theme_name) return FALSE;
    const char *path = NULL;
    const char *env = g_getenv("ATLAS_CONFIG");
    if (!env || !*env) env = g_getenv("MT_CONFIG");
    if (env && *env) path = env;
    else path = mt_config_default_path();

    char *contents = NULL;
    gboolean existed = g_file_get_contents(path, &contents, NULL, NULL);
    GString *out = g_string_new(NULL);
    gboolean wrote_theme = FALSE;
    if (existed && contents) {
        char **lines = g_strsplit(contents, "\n", -1);
        int n = g_strv_length(lines);
        for (int i = 0; i < n; i++) {
            const char *line = lines[i];
            if (i == n - 1 && line[0] == '\0') break;
            const char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            gboolean is_theme = FALSE;
            if (*p && *p != '#') {
                const char *eq = strchr(p, '=');
                if (eq) {
                    size_t klen = (size_t)(eq - p);
                    while (klen > 0 && (p[klen - 1] == ' ' || p[klen - 1] == '\t')) klen--;
                    if (klen == 5 && !g_ascii_strncasecmp(p, "theme", 5)) is_theme = TRUE;
                }
            }
            if (is_theme) {
                if (!wrote_theme) {
                    g_string_append_printf(out, "theme = %s\n", theme_name);
                    wrote_theme = TRUE;
                }
            } else {
                g_string_append(out, line);
                g_string_append_c(out, '\n');
            }
        }
        g_strfreev(lines);
    }
    g_free(contents);
    if (!wrote_theme) g_string_append_printf(out, "theme = %s\n", theme_name);

    char *dir = g_path_get_dirname(path);
    gboolean ok = FALSE;
    if (!dir || !*dir || g_mkdir_with_parents(dir, 0700) == 0) {
        char *tmp = g_strdup_printf("%s.tmp.%ld", path, (long)getpid());
        ok = g_file_set_contents(tmp, out->str, (gssize)out->len, NULL);
        if (ok && g_rename(tmp, path) != 0) ok = FALSE;
        if (!ok) g_remove(tmp);
        g_free(tmp);
    }
    g_free(dir);
    g_string_free(out, TRUE);
    return ok;
}
