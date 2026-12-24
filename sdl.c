/*
 * SDL3 display driver for QEmacs
 *
 * Copyright (c) 2026
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#ifdef CONFIG_FONTCONFIG
#include <fontconfig/fontconfig.h>
#endif
#if defined(CONFIG_WIN32) || defined(CONFIG_SDL_WIN32) || defined(_WIN32) || defined(__CYGWIN__)
#define SDL_WIN32_FONTS 1
#endif
#ifdef SDL_WIN32_FONTS
#include <windows.h>
#endif

#define SDL_EVENT_POLL_INTERVAL 10
#define SDL_FONT_DPI 96

typedef struct SDLFallbackFont {
    TTF_Font *font;
    char *path;
    int face;
} SDLFallbackFont;

typedef struct SDLFontData {
    TTF_Font *font;
    char primary_path[MAX_FILENAME_SIZE];
    int primary_face;
    SDLFallbackFont *fallbacks;
    int nb_fallbacks;
    int max_fallbacks;
    char family[256];
    int style;
    int size;
    char32_t *missing;
    int nb_missing;
    int max_missing;
} SDLFontData;

typedef struct SDLBitmap {
    unsigned char *data;
    int pitch;
} SDLBitmap;

typedef struct SDLState {
    QEmacsState *qs;
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    SDL_Surface *surface;
    TTF_TextEngine *text_engine;
    URLTimer *timer;
    int sdl_initialized;
    int ttf_initialized;
    int text_input_active;
    int suppress_text_input;
    float scale;
    int scale_override;
    QEFont *preedit_font;
    int preedit_style;
    int preedit_size;
    char preedit[256];
    int has_preedit;
    int cursor_x, cursor_y, cursor_w, cursor_h;
} SDLState;

static const char *sdl_geometry_str;
static const char *sdl_scale_str;
static int sdl_font_ptsize;
#ifdef CONFIG_FONTCONFIG
static int sdl_fontconfig_initialized;
#endif

static const char * const sdl_default_fonts[NB_FONT_FAMILIES] = {
#ifdef SDL_WIN32_FONTS
    "Consolas,Courier New",
    "Times New Roman,Georgia",
    "Segoe UI,Arial",
#else
    "monospace",
    "serif",
    "sans-serif",
#endif
};

static const char * const sdl_fallback_families[] = {
#ifdef SDL_WIN32_FONTS
    "Segoe UI", "Arial", "Tahoma",
    "Microsoft YaHei", "SimSun", "NSimSun", "SimHei",
    "Meiryo", "Yu Gothic", "Malgun Gothic", "MS Gothic", "MingLiU",
    "Segoe UI Symbol", "Segoe UI Emoji", "Cambria Math",
#else
    "sans-serif", "serif", "monospace",
    "Noto Sans CJK SC", "Droid Sans Fallback", "DejaVu Sans",
    "Noto Sans Symbols2", "Symbola",
#endif
    NULL,
};

static void sdl_event_timer(void *opaque);

/******************************************************/
/* string, file and platform font helpers */

static int sdl_file_exists(const char *path)
{
    SDL_IOStream *io;

    if (!path || !*path)
        return 0;
    io = SDL_IOFromFile(path, "rb");
    if (!io)
        return 0;
    SDL_CloseIO(io);
    return 1;
}

static int sdl_is_path(const char *str)
{
    return strchr(str, '/') || strchr(str, '\\');
}

#ifdef SDL_WIN32_FONTS

static int sdl_strncasecmp(const char *s1, const char *s2, int n)
{
    while (n-- > 0) {
        int c1 = qe_tolower((unsigned char)*s1++);
        int c2 = qe_tolower((unsigned char)*s2++);
        if (c1 != c2)
            return c1 - c2;
        if (c1 == 0)
            break;
    }
    return 0;
}

static int sdl_win_font_name_score(const char *name, const char *family)
{
    int flen, nlen, score = 0;
    const char *base;

    flen = (int)strlen(family);
    if (!flen || sdl_strncasecmp(name, family, flen) != 0)
        return 0;
    if (name[flen] && name[flen] != ' ' && name[flen] != '&' && name[flen] != '(')
        return 0;

    base = name;
    nlen = (int)strlen(base);
    if (nlen > 0 && base[nlen - 1] == ')') {
        const char *p = base;
        while (*p && *p != '(')
            p++;
        nlen = (int)(p - base);
        while (nlen > 0 && base[nlen - 1] == ' ')
            nlen--;
    }
    if (nlen == flen)
        score = 2;
    else
        score = 1;
    return score;
}

static int sdl_win_utf16_to_utf8(const WCHAR *src, char *dst, int dst_size)
{
    int len = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, dst_size, NULL, NULL);
    return len > 0 && len <= dst_size;
}

static int sdl_win_find_font_file(const char *family, char *path, int path_size)
{
    static const WCHAR subkey[] =
        L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts";
    HKEY roots[2] = { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE };
    WCHAR windir[MAX_PATH];
    char windir8[MAX_FILENAME_SIZE];
    int best_score = 0;
    int found = 0;
    DWORD windir_len;
    int i;

    windir_len = GetWindowsDirectoryW(windir, (UINT)countof(windir));
    if (windir_len == 0 || windir_len >= countof(windir)
    ||  !sdl_win_utf16_to_utf8(windir, windir8, sizeof(windir8))) {
        windir8[0] = '\0';
    }

    for (i = 0; i < 2; i++) {
        HKEY key;
        DWORD index;

        if (RegOpenKeyExW(roots[i], subkey, 0, KEY_READ, &key) != ERROR_SUCCESS)
            continue;

        for (index = 0;; index++) {
            WCHAR name[512];
            WCHAR data[MAX_PATH];
            DWORD name_len = countof(name);
            DWORD data_len = sizeof(data);
            DWORD type = 0;
            char name8[1024], data8[MAX_FILENAME_SIZE];
            char full_path[MAX_FILENAME_SIZE];
            int score;

            if (RegEnumValueW(key, index, name, &name_len, NULL,
                              &type, (LPBYTE)data, &data_len) != ERROR_SUCCESS)
                break;
            if (type != REG_SZ)
                continue;
            name[countof(name) - 1] = L'\0';
            data[countof(data) - 1] = L'\0';
            if (!sdl_win_utf16_to_utf8(name, name8, sizeof(name8))
            ||  !sdl_win_utf16_to_utf8(data, data8, sizeof(data8)))
                continue;
            score = sdl_win_font_name_score(name8, family);
            if (score <= best_score)
                continue;
            if (strchr(data8, '\\') || strchr(data8, ':')) {
                pstrcpy(full_path, sizeof(full_path), data8);
            } else if (windir8[0]) {
                snprintf(full_path, sizeof(full_path), "%s\\Fonts\\%s",
                         windir8, data8);
            } else {
                pstrcpy(full_path, sizeof(full_path), data8);
            }
            if (!sdl_file_exists(full_path))
                continue;
            pstrcpy(path, path_size, full_path);
            best_score = score;
            found = 1;
            if (score >= 2)
                break;
        }
        RegCloseKey(key);
    }
    return found;
}

static int sdl_win_resolve_family(const char *family, char *path, int path_size)
{
    static const char * const fixed_families[] = {
        "Consolas", "Courier New", "Lucida Console", NULL
    };
    static const char * const serif_families[] = {
        "Times New Roman", "Georgia", "Cambria", NULL
    };
    static const char * const sans_families[] = {
        "Segoe UI", "Arial", "Tahoma", NULL
    };
    const char * const *list = NULL;
    int i;

    if (sdl_file_exists(family)) {
        pstrcpy(path, path_size, family);
        return 1;
    }
    if (!sdl_strncasecmp(family, "fixed", 5) && family[5] == '\0'
    ||  !sdl_strncasecmp(family, "monospace", 9) && family[9] == '\0'
    ||  !sdl_strncasecmp(family, "courier", 7) && family[7] == '\0') {
        list = fixed_families;
    } else
    if (!sdl_strncasecmp(family, "serif", 5) && family[5] == '\0'
    ||  !sdl_strncasecmp(family, "times", 5) && family[5] == '\0') {
        list = serif_families;
    } else
    if (!sdl_strncasecmp(family, "sans", 4) && family[4] == '\0'
    ||  !sdl_strncasecmp(family, "sans-serif", 10) && family[10] == '\0'
    ||  !sdl_strncasecmp(family, "helvetica", 9) && family[9] == '\0'
    ||  !sdl_strncasecmp(family, "arial", 5) && family[5] == '\0') {
        list = sans_families;
    }
    if (list) {
        for (i = 0; list[i]; i++) {
            if (sdl_win_find_font_file(list[i], path, path_size))
                return 1;
        }
        return 0;
    }
    return sdl_win_find_font_file(family, path, path_size);
}

#endif /* SDL_WIN32_FONTS */

#ifdef CONFIG_FONTCONFIG

static void sdl_fc_add_families(FcPattern *pat, const char *families,
                                char *out_path, int path_size, int *out_face,
                                int *found)
{
    const char *p = families;

    while (p && *p) {
        const char *q = strchr(p, ',');
        const char *s = p;
        const char *e = q ? q : p + strlen(p);
        char *family;

        while (s < e && qe_isspace((unsigned char)*s))
            s++;
        while (e > s && qe_isspace((unsigned char)e[-1]))
            e--;
        if (e > s) {
            family = qe_strndup(s, e - s);
            if (family) {
                if (!*found && sdl_is_path(family)
                &&  sdl_file_exists(family)) {
                    pstrcpy(out_path, path_size, family);
                    *out_face = 0;
                    *found = 1;
                } else if (!sdl_is_path(family)) {
                    FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)family);
                }
                qe_free(&family);
            }
        }
        if (!q)
            break;
        p = q + 1;
    }
}

static int sdl_fc_resolve_font(const char *families, int bold, int italic,
                               char32_t need_char, char *path, int path_size,
                               int *facep)
{
    FcPattern *pat, *match;
    FcResult result;
    FcChar8 *file = NULL;
    int found = 0;
    int face = 0;

    if (!sdl_fontconfig_initialized) {
        if (!FcInit())
            return 0;
        sdl_fontconfig_initialized = 1;
    }

    pat = FcPatternCreate();
    if (!pat)
        return 0;

    sdl_fc_add_families(pat, families, path, path_size, &face, &found);
    if (found) {
        FcPatternDestroy(pat);
        *facep = face;
        return 1;
    }
    if (bold)
        FcPatternAddInteger(pat, FC_WEIGHT, FC_WEIGHT_BOLD);
    if (italic)
        FcPatternAddInteger(pat, FC_SLANT, FC_SLANT_ITALIC);
    if (need_char) {
        FcCharSet *cs = FcCharSetCreate();
        if (cs) {
            FcCharSetAddChar(cs, need_char);
            FcPatternAddCharSet(pat, FC_CHARSET, cs);
            FcCharSetDestroy(cs);
        }
    }
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    match = FcFontMatch(NULL, pat, &result);
    if (match) {
        if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch
        &&  file && *file) {
            pstrcpy(path, path_size, (const char *)file);
            if (FcPatternGetInteger(match, FC_INDEX, 0, &face) != FcResultMatch)
                face = 0;
            *facep = face;
            found = 1;
        }
        FcPatternDestroy(match);
    }
    FcPatternDestroy(pat);
    return found;
}

#endif /* CONFIG_FONTCONFIG */

static int sdl_resolve_font_list(const char *families, int bold, int italic,
                                 char32_t need_char, char *path, int path_size,
                                 int *facep)
{
    *facep = 0;
#ifndef SDL_WIN32_FONTS
#ifdef CONFIG_FONTCONFIG
    if (sdl_fc_resolve_font(families, bold, italic, need_char,
                            path, path_size, facep))
        return 1;
    return 0;
#else
    return 0;
#endif
#else
    {
        const char *p = families;

        while (p && *p) {
            const char *q = strchr(p, ',');
            const char *s = p;
            const char *e = q ? q : p + strlen(p);
            char *family;

            while (s < e && qe_isspace((unsigned char)*s))
                s++;
            while (e > s && qe_isspace((unsigned char)e[-1]))
                e--;
            if (e > s) {
                family = qe_strndup(s, e - s);
                if (family) {
                    int ok = sdl_win_resolve_family(family, path, path_size);
                    qe_free(&family);
                    if (ok)
                        return 1;
                }
            }
            if (!q)
                break;
            p = q + 1;
        }
        (void)bold;
        (void)italic;
        (void)need_char;
        (void)facep;
        return 0;
    }
#endif
}

/******************************************************/
/* SDL3_ttf font management */

static void sdl_ttf_font_metrics(TTF_Font *font, int *ascentp, int *descentp)
{
    int ascent = TTF_GetFontAscent(font);
    int descent = TTF_GetFontDescent(font);
    int height = TTF_GetFontHeight(font);

    if (ascent < 0)
        ascent = 0;
    if (descent < 0)
        descent = -descent;
    if (ascent + descent < height)
        descent = height - ascent;
    if (descent < 0)
        descent = 0;
    *ascentp = ascent;
    *descentp = descent;
}

static TTF_Font *sdl_open_ttf_file(const char *path, int face, int size, int style)
{
    SDL_PropertiesID props;
    TTF_Font *font;
    int ttf_style = TTF_STYLE_NORMAL;

    props = SDL_CreateProperties();
    if (!props)
        return NULL;
    SDL_SetStringProperty(props, TTF_PROP_FONT_CREATE_FILENAME_STRING, path);
    SDL_SetFloatProperty(props, TTF_PROP_FONT_CREATE_SIZE_FLOAT, (float)size);
    SDL_SetNumberProperty(props, TTF_PROP_FONT_CREATE_FACE_NUMBER, face);
    SDL_SetNumberProperty(props, TTF_PROP_FONT_CREATE_HORIZONTAL_DPI_NUMBER,
                          SDL_FONT_DPI);
    SDL_SetNumberProperty(props, TTF_PROP_FONT_CREATE_VERTICAL_DPI_NUMBER,
                          SDL_FONT_DPI);
    font = TTF_OpenFontWithProperties(props);
    SDL_DestroyProperties(props);
    if (!font)
        return NULL;
    if (style & QE_FONT_STYLE_BOLD)
        ttf_style |= TTF_STYLE_BOLD;
    if (style & QE_FONT_STYLE_ITALIC)
        ttf_style |= TTF_STYLE_ITALIC;
    TTF_SetFontStyle(font, (TTF_FontStyleFlags)ttf_style);
    return font;
}

static int sdl_font_has_file(SDLFontData *fd, const char *path, int face)
{
    int i;

    if (!strcmp(fd->primary_path, path) && fd->primary_face == face)
        return 1;
    for (i = 0; i < fd->nb_fallbacks; i++) {
        if (fd->fallbacks[i].face == face
        &&  fd->fallbacks[i].path
        &&  !strcmp(fd->fallbacks[i].path, path))
            return 1;
    }
    return 0;
}

static int sdl_font_is_missing(SDLFontData *fd, char32_t cc)
{
    int i;

    for (i = 0; i < fd->nb_missing; i++) {
        if (fd->missing[i] == cc)
            return 1;
    }
    return 0;
}

static void sdl_font_mark_missing(SDLFontData *fd, char32_t cc)
{
    char32_t *p;

    if (fd->nb_missing >= fd->max_missing) {
        int new_max = fd->max_missing ? fd->max_missing * 2 : 16;
        if (new_max > 1024)
            return;
        p = qe_realloc_array(&fd->missing, new_max);
        if (!p)
            return;
        fd->max_missing = new_max;
    }
    fd->missing[fd->nb_missing++] = cc;
}

static int sdl_font_add_file(QEditScreen *s, QEFont *font, SDLFontData *fd,
                             const char *path, int face, char32_t need_char)
{
    TTF_Font *ft;
    char *dup;

    if (sdl_font_has_file(fd, path, face))
        return 0;
    ft = sdl_open_ttf_file(path, face, fd->size, fd->style);
    if (!ft)
        return 0;
    if (need_char && !TTF_FontHasGlyph(ft, need_char)) {
        TTF_CloseFont(ft);
        return 0;
    }
    if (fd->nb_fallbacks >= fd->max_fallbacks) {
        int new_max = fd->max_fallbacks ? fd->max_fallbacks * 2 : 4;
        SDLFallbackFont *new_fb = qe_realloc_array(&fd->fallbacks, new_max);
        if (!new_fb) {
            TTF_CloseFont(ft);
            return 0;
        }
        fd->max_fallbacks = new_max;
    }
    dup = qe_strdup(path);
    if (!dup) {
        TTF_CloseFont(ft);
        return 0;
    }
    fd->fallbacks[fd->nb_fallbacks].font = ft;
    fd->fallbacks[fd->nb_fallbacks].path = dup;
    fd->fallbacks[fd->nb_fallbacks].face = face;
    fd->nb_fallbacks++;
    /* Do not update font->ascent/descent here: QEmacs caches line heights
       from those metrics and all lines using the font would shift. */
    (void)s;
    (void)font;
    return 1;
}

static void sdl_font_add_missing(QEditScreen *s, QEFont *font, SDLFontData *fd,
                                 char32_t cc)
{
    char path[MAX_FILENAME_SIZE];
    int face, i;
    int bold = (fd->style & QE_FONT_STYLE_BOLD) != 0;
    int italic = (fd->style & QE_FONT_STYLE_ITALIC) != 0;

    if (sdl_resolve_font_list(fd->family, bold, italic, cc,
                              path, sizeof(path), &face)) {
        if (sdl_font_add_file(s, font, fd, path, face, cc))
            return;
    }
    for (i = 0; sdl_fallback_families[i]; i++) {
        if (sdl_resolve_font_list(sdl_fallback_families[i], bold, italic, cc,
                                  path, sizeof(path), &face)) {
            if (sdl_font_add_file(s, font, fd, path, face, cc))
                return;
        }
    }
}

static TTF_Font *sdl_font_find_font(QEditScreen *s, QEFont *font,
                                    SDLFontData *fd, char32_t cc)
{
    int i;

    if (cc < ' ' || cc == 0x7f)
        return fd->font;
    if (TTF_FontHasGlyph(fd->font, cc))
        return fd->font;
    for (i = 0; i < fd->nb_fallbacks; i++) {
        if (TTF_FontHasGlyph(fd->fallbacks[i].font, cc))
            return fd->fallbacks[i].font;
    }
    if (sdl_font_is_missing(fd, cc))
        return fd->font;
    sdl_font_add_missing(s, font, fd, cc);
    for (i = 0; i < fd->nb_fallbacks; i++) {
        if (TTF_FontHasGlyph(fd->fallbacks[i].font, cc))
            return fd->fallbacks[i].font;
    }
    sdl_font_mark_missing(fd, cc);
    return fd->font;
}

static int sdl_encode_utf8(char *dst, int dst_size,
                           const char32_t *str, int len)
{
    char tmp[8];
    int i, n = 0;

    for (i = 0; i < len; i++) {
        char32_t c = str[i];
        int l;

        if (c == 0)
            continue;
        l = utf8_encode(tmp, c);
        if (l <= 0 || n + l >= dst_size)
            break;
        memcpy(dst + n, tmp, l);
        n += l;
    }
    dst[n] = '\0';
    return n;
}

static void sdl_fill_rect_color(SDL_Surface *surface,
                                int x, int y, int w, int h, QEColor color)
{
    SDL_Rect rect;
    Uint32 col;

    if (w <= 0 || h <= 0)
        return;
    col = SDL_MapSurfaceRGBA(surface, QERGB_RED(color), QERGB_GREEN(color),
                             QERGB_BLUE(color), 255);
    rect.x = x;
    rect.y = y;
    rect.w = w;
    rect.h = h;
    SDL_FillSurfaceRect(surface, &rect, col);
}

/******************************************************/
/* SDL display driver functions */

static int sdl_dpy_probe(void)
{
    if (force_tty)
        return 0;
#ifdef SDL_WIN32_FONTS
    return 2;
#else
    if (getenv("SDL_VIDEODRIVER") || getenv("SDL_VIDEO_DRIVER")
    ||  getenv("WAYLAND_DISPLAY") || getenv("DISPLAY"))
        return 2;
    return 0;
#endif
}

static void sdl_dpy_fill_rectangle(QEditScreen *s,
                                   int x, int y, int w, int h, QEColor color)
{
    SDLState *st = s->priv_data;

    if (!st || !st->surface)
        return;
    sdl_fill_rect_color(st->surface, x, y, w, h, color);
}

static void sdl_update_text_input_area(SDLState *st)
{
    SDL_Rect rect;
    int ww, wh;

    if (!st || !st->window || !st->surface)
        return;
    if (!SDL_GetWindowSize(st->window, &ww, &wh) || ww <= 0 || wh <= 0)
        return;
    if (st->surface->w <= 0 || st->surface->h <= 0)
        return;
    rect.x = (int)((long long)st->cursor_x * ww / st->surface->w);
    rect.y = (int)((long long)st->cursor_y * wh / st->surface->h);
    rect.w = (int)((long long)st->cursor_w * ww / st->surface->w);
    rect.h = (int)((long long)st->cursor_h * wh / st->surface->h);
    if (rect.w < 1) rect.w = 1;
    if (rect.h < 1) rect.h = 1;
    SDL_SetTextInputArea(st->window, &rect, 0);
}

static void sdl_dpy_xor_rectangle(QEditScreen *s,
                                  int x, int y, int w, int h, QEColor color)
{
    SDLState *st = s->priv_data;
    SDL_Surface *surface;
    Uint32 mask, *p;
    int xx, yy, x2, y2;

    if (!st || !(surface = st->surface))
        return;
    st->cursor_x = x;
    st->cursor_y = y;
    st->cursor_w = w;
    st->cursor_h = h;
    sdl_update_text_input_area(st);
    x2 = x + w;
    y2 = y + h;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (x2 > surface->w)
        x2 = surface->w;
    if (y2 > surface->h)
        y2 = surface->h;
    if (x >= x2 || y >= y2)
        return;
    {
        const SDL_PixelFormatDetails *fmt =
            SDL_GetPixelFormatDetails(surface->format);
        if (!fmt || fmt->bytes_per_pixel != 4) {
            sdl_fill_rect_color(surface, x, y, x2 - x, y2 - y,
                                QERGB(255, 255, 255));
            return;
        }
        mask = fmt->Rmask | fmt->Gmask | fmt->Bmask;
    }
    SDL_LockSurface(surface);
    for (yy = y; yy < y2; yy++) {
        p = (Uint32 *)((Uint8 *)surface->pixels + yy * surface->pitch) + x;
        for (xx = x; xx < x2; xx++)
            *p++ ^= mask;
    }
    SDL_UnlockSurface(surface);
    (void)color;
}

static void sdl_dpy_set_clip(QEditScreen *s, int x, int y, int w, int h)
{
    SDLState *st = s->priv_data;
    SDL_Rect rect;

    if (!st || !st->surface)
        return;
    rect.x = x;
    rect.y = y;
    rect.w = w > 0 ? w : 0;
    rect.h = h > 0 ? h : 0;
    SDL_SetSurfaceClipRect(st->surface, &rect);
}

static QEFont *sdl_dpy_open_font(QEditScreen *s, int style, int size)
{
    QEmacsState *qs = s->qs;
    SDLState *st = s->priv_data;
    QEFont *font;
    SDLFontData *fd;
    char path[MAX_FILENAME_SIZE];
    char family_list[256];
    const char *default_family;
    int face, font_index, bold, italic, pixel_size;
    char *list, *tok;

    if (size <= 0)
        size = 12;
    pixel_size = size;
    if (st && st->scale > 0.0f)
        pixel_size = max_int(1, (int)(size * st->scale + 0.5f));
    font_index = (style & QE_FONT_FAMILY_MASK) - 1;
    if ((unsigned)font_index >= NB_FONT_FAMILIES)
        font_index = 0;
    default_family = qs ? qs->system_fonts[font_index] : "";
    if (!default_family || default_family[0] == '\0')
        default_family = sdl_default_fonts[font_index];
    pstrcpy(family_list, sizeof(family_list), default_family);
    bold = (style & QE_FONT_STYLE_BOLD) != 0;
    italic = (style & QE_FONT_STYLE_ITALIC) != 0;

    if (!sdl_resolve_font_list(family_list, bold, italic, 0,
                               path, sizeof(path), &face))
        return NULL;

    font = qe_mallocz(QEFont);
    fd = qe_mallocz(SDLFontData);
    if (!font || !fd) {
        qe_free(&font);
        qe_free(&fd);
        return NULL;
    }
    fd->font = sdl_open_ttf_file(path, face, pixel_size, style);
    if (!fd->font) {
        qe_free(&font);
        qe_free(&fd);
        return NULL;
    }
    fd->style = style;
    fd->size = pixel_size;
    pstrcpy(fd->primary_path, sizeof(fd->primary_path), path);
    fd->primary_face = face;
    pstrcpy(fd->family, sizeof(fd->family), family_list);
    font->priv_data = fd;
    sdl_ttf_font_metrics(fd->font, &font->ascent, &font->descent);

    /* open explicitly configured fallback fonts */
    list = qe_strdup(family_list);
    if (list) {
        tok = list;
        while (*tok) {
            char *end = strchr(tok, ',');
            if (end)
                *end = '\0';
            while (*tok && qe_isspace((unsigned char)*tok))
                tok++;
            if (*tok) {
                char *e = tok + strlen(tok);
                while (e > tok && qe_isspace((unsigned char)e[-1]))
                    *--e = '\0';
                if (*tok
                &&  sdl_resolve_font_list(tok, bold, italic, 0,
                                          path, sizeof(path), &face)) {
                    sdl_font_add_file(s, font, fd, path, face, 0);
                }
            }
            if (!end)
                break;
            tok = end + 1;
        }
        qe_free(&list);
    }
    return font;
}

static void sdl_dpy_close_font(QEditScreen *s, QEFont **fontp)
{
    QEFont *font = *fontp;
    SDLFontData *fd;
    int i;

    if (!font)
        return;
    fd = font->priv_data;
    if (fd) {
        if (fd->font)
            TTF_CloseFont(fd->font);
        for (i = 0; i < fd->nb_fallbacks; i++) {
            if (fd->fallbacks[i].font)
                TTF_CloseFont(fd->fallbacks[i].font);
            qe_free(&fd->fallbacks[i].path);
        }
        qe_free(&fd->fallbacks);
        qe_free(&fd->missing);
        qe_free(&fd);
    }
    memset(font, 0, sizeof(*font));
    qe_free(fontp);
    (void)s;
}

static void sdl_dpy_text_metrics(QEditScreen *s, QEFont *font,
                                 QECharMetrics *metrics,
                                 const char32_t *str, int len)
{
    SDLFontData *fd = font->priv_data;
    char utf8[MAX_SCREEN_WIDTH * 4 + 1];
    int i = 0, w = 0, h = 0;
    int ascent, descent;

    if (!fd || !fd->font) {
        metrics->font_ascent = 1;
        metrics->font_descent = 0;
        metrics->width = len;
        return;
    }
    ascent = font->ascent;
    descent = font->descent;
    if (len == 1 && str[0] >= ' ' && str[0] != 0x7f) {
        TTF_Font *f = sdl_font_find_font(s, font, fd, str[0]);
        int minx, maxx, miny, maxy, advance, fa, fdes;

        sdl_ttf_font_metrics(f, &fa, &fdes);
        if (fa > ascent)
            ascent = fa;
        if (fdes > descent)
            descent = fdes;
        if (TTF_GetGlyphMetrics(f, str[0], &minx, &maxx, &miny, &maxy,
                                &advance)) {
            w = advance;
        } else {
            int n = sdl_encode_utf8(utf8, sizeof(utf8), str, 1);
            if (n > 0)
                TTF_GetStringSize(f, utf8, n, &w, &h);
        }
    } else {
        while (i < len) {
            int start = i, n, fa, fdes;
            TTF_Font *f = sdl_font_find_font(s, font, fd, str[i]);

            sdl_ttf_font_metrics(f, &fa, &fdes);
            if (fa > ascent)
                ascent = fa;
            if (fdes > descent)
                descent = fdes;
            i++;
            while (i < len && sdl_font_find_font(s, font, fd, str[i]) == f)
                i++;
            n = sdl_encode_utf8(utf8, sizeof(utf8), str + start, i - start);
            if (n > 0) {
                int rw = 0;
                TTF_GetStringSize(f, utf8, n, &rw, &h);
                w += rw;
            }
        }
    }
    metrics->font_ascent = ascent;
    metrics->font_descent = descent;
    metrics->width = w;
}

static void sdl_dpy_draw_text(QEditScreen *s, QEFont *font,
                              int x0, int y_base, const char32_t *str, int len,
                              QEColor color)
{
    SDLState *st = s->priv_data;
    SDLFontData *fd = font->priv_data;
    char utf8[MAX_SCREEN_WIDTH * 4 + 1];
    int i = 0, w = 0, h = 0;

    if (!st || !st->surface || !fd || !fd->font)
        return;
    while (i < len) {
        int start = i, n, rw = 0, ascent;
        TTF_Font *f = sdl_font_find_font(s, font, fd, str[i]);

        i++;
        while (i < len && sdl_font_find_font(s, font, fd, str[i]) == f)
            i++;
        n = sdl_encode_utf8(utf8, sizeof(utf8), str + start, i - start);
        if (n <= 0)
            continue;
        TTF_GetStringSize(f, utf8, n, &rw, &h);
        {
            TTF_Text *text = TTF_CreateText(st->text_engine, f, utf8, n);
            if (text) {
                int y0;
                TTF_SetTextColor(text, QERGB_RED(color), QERGB_GREEN(color),
                                 QERGB_BLUE(color), 255);
                ascent = TTF_GetFontAscent(f);
                if (ascent < 0)
                    ascent = 0;
                y0 = y_base - ascent;
                TTF_DrawSurfaceText(text, x0 + w, y0, st->surface);
                TTF_DestroyText(text);
            }
        }
        w += rw;
    }
    if (font->style & QE_FONT_DECORATION_MASK) {
        int y0 = y_base - font->ascent;
        int x1 = x0 + w;
        int y1 = y_base + font->descent;
        int ht = y1 - y0;
        int dh = max_int(1, (font->descent + 2) / 4);
        int dw = dh;

        if (font->style & QE_FONT_STYLE_UNDERLINE) {
            int y = y_base + (font->descent + 1) / 3;
            sdl_fill_rect_color(st->surface, x0, y, w, dh, color);
        }
        if (font->style & QE_FONT_STYLE_LINE_THROUGH) {
            int y = y_base - (font->ascent / 2 - 1);
            sdl_fill_rect_color(st->surface, x0, y, w, dh, color);
        }
        if (font->style & (QE_FONT_STYLE_OVERLINE | QE_FONT_STYLE_BOX)) {
            sdl_fill_rect_color(st->surface, x0, y0 - dh, w, dh, color);
        }
        if (font->style & QE_FONT_STYLE_BOX) {
            sdl_fill_rect_color(st->surface, x0 - dw, y0 - dh, dw,
                                ht + dh + dh, color);
            sdl_fill_rect_color(st->surface, x1, y0 - dh, dw,
                                ht + dh + dh, color);
            sdl_fill_rect_color(st->surface, x0, y1, w, dh, color);
        }
    }
}

static int sdl_preedit_decode(const char *text, char32_t *out, int max)
{
    const char *p = text;
    int n = 0;

    while (p && *p && n < max) {
        const char *p1 = p;
        char32_t cc = utf8_decode(&p);
        if (p == p1)
            break;
        out[n++] = cc;
    }
    return n;
}

static int sdl_preedit_prepare(QEditScreen *s, unsigned char **savedp,
                               SDL_Rect *rectp, SDL_Rect *clip_old,
                               int *had_clip)
{
    SDLState *st = s->priv_data;
    SDL_Surface *surface;
    char32_t chars[256];
    QECharMetrics metrics;
    unsigned char *saved;
    int len, x, y, w, h, row, surf_w, surf_h;

    *savedp = NULL;
    *had_clip = 0;
    if (!st || !st->surface || !st->has_preedit || !st->preedit_font)
        return 0;
    len = sdl_preedit_decode(st->preedit, chars, countof(chars));
    if (len <= 0)
        return 0;
    surface = st->surface;
    surf_w = surface->w;
    surf_h = surface->h;
    if (surf_w <= 0 || surf_h <= 0)
        return 0;
    sdl_dpy_text_metrics(s, st->preedit_font, &metrics, chars, len);
    x = st->cursor_x;
    y = st->cursor_y;
    w = metrics.width + 4;
    h = metrics.font_ascent + metrics.font_descent + 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (w > surf_w) w = surf_w;
    if (h > surf_h) h = surf_h;
    if (x + w > surf_w) x = surf_w - w;
    if (y + h > surf_h) y = surf_h - h;
    if (w <= 0 || h <= 0)
        return 0;
    saved = qe_malloc_array(unsigned char, (size_t)w * h * 4);
    if (!saved)
        return 0;
    *had_clip = SDL_GetSurfaceClipRect(surface, clip_old);
    SDL_SetSurfaceClipRect(surface, NULL);
    SDL_LockSurface(surface);
    for (row = 0; row < h; row++) {
        memcpy(saved + row * w * 4,
               (unsigned char *)surface->pixels + (y + row) * surface->pitch + x * 4,
               w * 4);
    }
    SDL_UnlockSurface(surface);
    sdl_fill_rect_color(surface, x, y, w, h, QERGB(0x18, 0x30, 0x60));
    sdl_dpy_draw_text(s, st->preedit_font, x + 2,
                      y + 1 + metrics.font_ascent, chars, len,
                      QERGB(0xff, 0xff, 0xff));
    *savedp = saved;
    rectp->x = x;
    rectp->y = y;
    rectp->w = w;
    rectp->h = h;
    return 1;
}

static void sdl_preedit_restore(QEditScreen *s, unsigned char *saved,
                                SDL_Rect *rect, SDL_Rect *clip_old,
                                int had_clip)
{
    SDLState *st = s->priv_data;
    SDL_Surface *surface;
    int row;

    if (!st || !st->surface)
        return;
    surface = st->surface;
    if (saved) {
        SDL_LockSurface(surface);
        for (row = 0; row < rect->h; row++) {
            memcpy((unsigned char *)surface->pixels
                   + (rect->y + row) * surface->pitch + rect->x * 4,
                   saved + row * rect->w * 4, rect->w * 4);
        }
        SDL_UnlockSurface(surface);
        qe_free(&saved);
    }
    SDL_SetSurfaceClipRect(surface, had_clip ? clip_old : NULL);
}

static void sdl_dpy_flush(QEditScreen *s)
{
    SDLState *st = s->priv_data;
    unsigned char *saved = NULL;
    SDL_Rect save_rect, old_clip;
    int had_clip = 0;

    if (!st || !st->renderer || !st->texture || !st->surface)
        return;
    sdl_preedit_prepare(s, &saved, &save_rect, &old_clip, &had_clip);
    SDL_UpdateTexture(st->texture, NULL, st->surface->pixels,
                      st->surface->pitch);
    SDL_SetRenderDrawColor(st->renderer, 0, 0, 0, 255);
    SDL_RenderClear(st->renderer);
    SDL_RenderTexture(st->renderer, st->texture, NULL, NULL);
    SDL_RenderPresent(st->renderer);
    if (saved)
        sdl_preedit_restore(s, saved, &save_rect, &old_clip, had_clip);
}

static int sdl_dpy_is_user_input_pending(QEditScreen *s)
{
    (void)s;
    SDL_PumpEvents();
    return SDL_HasEvents(SDL_EVENT_KEY_DOWN, SDL_EVENT_MOUSE_WHEEL);
}

static void sdl_dpy_selection_activate(QEditScreen *s)
{
    QEmacsState *qs = s->qs;
    EditBuffer *b = qs->yank_buffers[qs->yank_current];
    char *buf;
    int size, len;

    if (!b)
        return;
    size = eb_get_content_size(b) + 1;
    buf = qe_malloc_array(char, size);
    if (!buf)
        return;
    len = eb_get_contents(b, buf, size, 0);
    if (len > 0)
        SDL_SetClipboardText(buf);
    qe_free(&buf);
}

static void sdl_dpy_selection_request(QEditScreen *s)
{
    QEmacsState *qs = s->qs;
    EditBuffer *b;
    char *text, *cur;
    int cur_size;

    text = SDL_GetClipboardText();
    if (!text)
        return;
    if (!*text) {
        SDL_free(text);
        return;
    }
    b = qs->yank_buffers[qs->yank_current];
    if (b) {
        cur_size = eb_get_content_size(b) + 1;
        cur = qe_malloc_array(char, cur_size);
        if (cur) {
            int cur_len = eb_get_contents(b, cur, cur_size, 0);
            int same = (cur_len == (int)strlen(text)
                     && !memcmp(cur, text, cur_len));
            qe_free(&cur);
            if (same) {
                SDL_free(text);
                return;
            }
        }
    }
    b = qe_new_yank_buffer(qs, NULL);
    if (b) {
        eb_set_charset(b, &charset_utf8, EOL_UNIX);
        eb_write(b, 0, text, strlen(text));
    }
    SDL_free(text);
}

static void sdl_dpy_full_screen(QEditScreen *s, int full_screen)
{
    SDLState *st = s->priv_data;

    if (st && st->window)
        SDL_SetWindowFullscreen(st->window, full_screen);
}

static void sdl_dpy_sound_bell(QEditScreen *s)
{
    SDLState *st = s->priv_data;

    if (st && st->window)
        SDL_FlashWindow(st->window, SDL_FLASH_BRIEFLY);
}

static int sdl_create_surface(QEditScreen *s, int w, int h)
{
    SDLState *st = s->priv_data;
    SDL_Rect full;

    if (w < 1)
        w = 1;
    if (h < 1)
        h = 1;
    if (st->surface && st->texture
    &&  st->surface->w == w && st->surface->h == h) {
        s->width = w;
        s->height = h;
        return 0;
    }
    if (st->surface) {
        SDL_DestroySurface(st->surface);
        st->surface = NULL;
    }
    if (st->texture) {
        SDL_DestroyTexture(st->texture);
        st->texture = NULL;
    }
    st->surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ARGB8888);
    if (!st->surface)
        return -1;
    st->texture = SDL_CreateTexture(st->renderer, SDL_PIXELFORMAT_ARGB8888,
                                    SDL_TEXTUREACCESS_STREAMING, w, h);
    if (!st->texture) {
        SDL_DestroySurface(st->surface);
        st->surface = NULL;
        return -1;
    }
    SDL_SetTextureScaleMode(st->texture, SDL_SCALEMODE_LINEAR);
    SDL_SetTextureBlendMode(st->texture, SDL_BLENDMODE_NONE);
    SDL_FillSurfaceRect(st->surface, NULL,
                        SDL_MapSurfaceRGBA(st->surface, 0, 0, 0, 255));
    s->width = w;
    s->height = h;
    s->clip_x1 = 0;
    s->clip_y1 = 0;
    s->clip_x2 = w;
    s->clip_y2 = h;
    full.x = 0;
    full.y = 0;
    full.w = w;
    full.h = h;
    SDL_SetSurfaceClipRect(st->surface, &full);
    return 0;
}

static void sdl_dpy_close(QEditScreen *s)
{
    SDLState *st = s->priv_data;

    if (!st)
        return;
    if (st->timer) {
        url_kill_timer(s->qs->up, &st->timer);
        st->timer = NULL;
    }
    if (st->window)
        SDL_StopTextInput(st->window);
    if (st->preedit_font)
        sdl_dpy_close_font(s, &st->preedit_font);
    if (st->text_engine)
        TTF_DestroySurfaceTextEngine(st->text_engine);
    if (st->texture)
        SDL_DestroyTexture(st->texture);
    if (st->surface)
        SDL_DestroySurface(st->surface);
    if (st->renderer)
        SDL_DestroyRenderer(st->renderer);
    if (st->window)
        SDL_DestroyWindow(st->window);
    if (st->ttf_initialized)
        TTF_Quit();
    if (st->sdl_initialized)
        SDL_Quit();
    qe_free(&st);
    s->priv_data = NULL;
}

static int sdl_dpy_init(QEditScreen *s, QEmacsState *qs, int w, int h)
{
    SDLState *st;
    QEStyleDef default_style;
    QEFont *font;
    int font_xsize, font_ysize, xsize, ysize;
    const char *p;

    st = qe_mallocz(SDLState);
    if (!st)
        return -1;
    st->qs = qs;
    s->priv_data = st;
    s->qs = qs;
    s->media = CSS_MEDIA_SCREEN;
    s->charset = &charset_utf8;

    /* SDL's preferred-Wayland heuristic falls back to X11 without fifo-v1. */
    if (!getenv("SDL_VIDEODRIVER") && !getenv("SDL_VIDEO_DRIVER")
    &&  getenv("WAYLAND_DISPLAY")) {
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");
    }
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        qe_free(&st);
        s->priv_data = NULL;
        return -1;
    }
    st->sdl_initialized = 1;
    if (!TTF_Init()) {
        fprintf(stderr, "TTF_Init: %s\n", SDL_GetError());
        sdl_dpy_close(s);
        return -1;
    }
    st->ttf_initialized = 1;

    st->scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (st->scale <= 0.0f)
        st->scale = 1.0f;
    {
        const char *scale_str = sdl_scale_str ? sdl_scale_str
                                              : getenv("QE_SDL_SCALE");
        if (scale_str && *scale_str) {
            char *end;
            double val = strtod(scale_str, &end);
            if (end != scale_str && val >= 1.0 && val <= 4.0) {
                st->scale = (float)val;
                st->scale_override = 1;
            }
        }
    }

    if (sdl_font_ptsize)
        qe_styles[0].font_size = sdl_font_ptsize;
    get_style(&default_style, 0, 0);
    font = sdl_dpy_open_font(s, default_style.font_style,
                             default_style.font_size);
    if (!font) {
        fprintf(stderr, "Could not open default SDL font: %s\n",
                SDL_GetError());
        sdl_dpy_close(s);
        return -1;
    }
    font_ysize = max_int(1, font->ascent + font->descent);
    font_xsize = max_int(1, glyph_width(s, font, 'x'));
    st->preedit_font = font;
    st->preedit_style = default_style.font_style | QE_FONT_STYLE_UNDERLINE;
    st->preedit_size = default_style.font_size;
    font->style = st->preedit_style;
    font->size = st->preedit_size;

    if (w > 0 && h > 0) {
        xsize = w;
        ysize = h;
    } else {
        xsize = max_int(1, (int)(128.0f * font_xsize / st->scale + 0.5f));
        ysize = max_int(1, (int)(50.0f * font_ysize / st->scale + 0.5f));
        if (sdl_geometry_str) {
            p = sdl_geometry_str;
            xsize = strtol_c(p, &p, 0);
            if (*p == 'x')
                p++;
            ysize = strtol_c(p, &p, 0);
            if (xsize <= 0 || ysize <= 0) {
                fprintf(stderr, "Invalid geometry '%s'\n", sdl_geometry_str);
                sdl_dpy_close(s);
                return -1;
            }
        }
    }

    st->window = SDL_CreateWindow("qemacs", xsize, ysize,
                                  SDL_WINDOW_RESIZABLE
                                  | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!st->window) {
        fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        sdl_dpy_close(s);
        return -1;
    }
    st->renderer = SDL_CreateRenderer(st->window, NULL);
    if (!st->renderer) {
        fprintf(stderr, "SDL_CreateRenderer: %s\n", SDL_GetError());
        sdl_dpy_close(s);
        return -1;
    }
    if (!SDL_GetWindowSizeInPixels(st->window, &xsize, &ysize)) {
        SDL_GetWindowSize(st->window, &xsize, &ysize);
    }
    if (sdl_create_surface(s, xsize, ysize) < 0) {
        fprintf(stderr, "SDL_CreateSurface: %s\n", SDL_GetError());
        sdl_dpy_close(s);
        return -1;
    }
    st->text_engine = TTF_CreateSurfaceTextEngine();
    if (!st->text_engine) {
        fprintf(stderr, "TTF_CreateSurfaceTextEngine: %s\n", SDL_GetError());
        sdl_dpy_close(s);
        return -1;
    }
    st->text_input_active = SDL_StartTextInput(st->window);
    if (!st->text_input_active) {
        fprintf(stderr, "SDL_StartTextInput: %s\n", SDL_GetError());
    }
    s->bitmap_format = QEBITMAP_FORMAT_RGBA32;
    s->video_format = QEBITMAP_FORMAT_RGBA32;
    st->timer = url_add_timer(qs->up, SDL_EVENT_POLL_INTERVAL, s,
                              sdl_event_timer);
    if (!st->timer) {
        fprintf(stderr, "Could not register SDL event timer\n");
        sdl_dpy_close(s);
        return -1;
    }
    return 0;
}

/******************************************************/
/* input events */

static int sdl_key_state(SDL_Keymod mod)
{
    int state = 0;

    if (mod & SDL_KMOD_SHIFT)
        state |= KEY_STATE_SHIFT;
    if (mod & SDL_KMOD_CTRL)
        state |= KEY_STATE_CONTROL;
    if (mod & SDL_KMOD_ALT)
        state |= KEY_STATE_META;
#ifdef CONFIG_DARWIN
    if (mod & SDL_KMOD_GUI)
        state |= KEY_STATE_COMMAND;
#endif
    return state;
}

static int sdl_special_key(SDL_Keycode key)
{
    switch (key) {
    case SDLK_UP:       return KEY_UP;
    case SDLK_DOWN:     return KEY_DOWN;
    case SDLK_RIGHT:    return KEY_RIGHT;
    case SDLK_LEFT:     return KEY_LEFT;
    case SDLK_BACKSPACE: return KEY_DEL;
    case SDLK_INSERT:   return KEY_INSERT;
    case SDLK_DELETE:   return KEY_DELETE;
    case SDLK_HOME:     return KEY_HOME;
    case SDLK_END:      return KEY_END;
    case SDLK_PAGEUP:   return KEY_PAGEUP;
    case SDLK_PAGEDOWN: return KEY_PAGEDOWN;
    case SDLK_TAB:      return KEY_TAB;
    case SDLK_RETURN:
    case SDLK_KP_ENTER: return KEY_RET;
    case SDLK_ESCAPE:   return KEY_ESC;
    case SDLK_F1:       return KEY_F1;
    case SDLK_F2:       return KEY_F2;
    case SDLK_F3:       return KEY_F3;
    case SDLK_F4:       return KEY_F4;
    case SDLK_F5:       return KEY_F5;
    case SDLK_F6:       return KEY_F6;
    case SDLK_F7:       return KEY_F7;
    case SDLK_F8:       return KEY_F8;
    case SDLK_F9:       return KEY_F9;
    case SDLK_F10:      return KEY_F10;
    case SDLK_F11:      return KEY_F11;
    case SDLK_F12:      return KEY_F12;
    case SDLK_F13:      return KEY_F13;
    case SDLK_F14:      return KEY_F14;
    case SDLK_F15:      return KEY_F15;
    case SDLK_F16:      return KEY_F16;
    case SDLK_F17:      return KEY_F17;
    case SDLK_F18:      return KEY_F18;
    case SDLK_F19:      return KEY_F19;
    case SDLK_F20:      return KEY_F20;
    default:            return -1;
    }
}

static void sdl_send_key(QEditScreen *s, int key)
{
    QEEvent ev;

    qe_event_clear(&ev);
    ev.key_event.type = QE_KEY_EVENT;
    ev.key_event.key = key;
    qe_handle_event(s->qs, &ev);
}

static void sdl_map_window_coords(QEditScreen *s, float x, float y,
                                  int *xp, int *yp)
{
    SDLState *st = s->priv_data;
    int ww = 0, wh = 0;

    if (st && st->window && st->surface
    &&  SDL_GetWindowSize(st->window, &ww, &wh) && ww > 0 && wh > 0) {
        x = x * st->surface->w / ww;
        y = y * st->surface->h / wh;
    }
    *xp = (int)(x + 0.5f);
    *yp = (int)(y + 0.5f);
}

static void sdl_send_button(QEditScreen *s, int type, float x, float y,
                            int button, SDL_Keymod mod)
{
    QEEvent ev;

    qe_event_clear(&ev);
    ev.button_event.type = type;
    ev.button_event.shift = sdl_key_state(mod);
    sdl_map_window_coords(s, x, y, &ev.button_event.x, &ev.button_event.y);
    ev.button_event.button = button;
    qe_handle_event(s->qs, &ev);
}

static void sdl_send_motion(QEditScreen *s, float x, float y, SDL_Keymod mod)
{
    QEEvent ev;

    qe_event_clear(&ev);
    ev.motion_event.type = QE_MOTION_EVENT;
    ev.motion_event.shift = sdl_key_state(mod);
    sdl_map_window_coords(s, x, y, &ev.motion_event.x, &ev.motion_event.y);
    qe_handle_event(s->qs, &ev);
}

static void sdl_handle_events(QEditScreen *s)
{
    SDLState *st = s->priv_data;
    SDL_Event ev;
    int need_expose = 0;
    int need_redraw = 0;
    int quit_sent = 0;

    if (!st || !st->window)
        return;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_EVENT_QUIT:
            if (!quit_sent) {
                quit_sent = 1;
                sdl_send_key(s, KEY_QUIT);
                sdl_send_key(s, KEY_EXIT);
            }
            break;
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            if (ev.window.windowID == SDL_GetWindowID(st->window)
            &&  !quit_sent) {
                quit_sent = 1;
                sdl_send_key(s, KEY_QUIT);
                sdl_send_key(s, KEY_EXIT);
            }
            break;
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            if (ev.window.windowID == SDL_GetWindowID(st->window)) {
                int w, h;
                if (!SDL_GetWindowSizeInPixels(st->window, &w, &h)) {
                    if (!SDL_GetWindowSize(st->window, &w, &h))
                        break;
                }
                if (sdl_create_surface(s, w, h) == 0)
                    need_expose = 1;
            }
            break;
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
            if (ev.window.windowID == SDL_GetWindowID(st->window)) {
                float scale = SDL_GetWindowDisplayScale(st->window);
                if (!st->scale_override && scale > 0.0f
                &&  (scale > st->scale + 0.001f
                ||   scale < st->scale - 0.001f)) {
                    int pstyle = st->preedit_style;
                    int psize = st->preedit_size;
                    st->scale = scale;
                    free_font_cache(s);
                    if (st->preedit_font) {
                        sdl_dpy_close_font(s, &st->preedit_font);
                        st->preedit_font = sdl_dpy_open_font(s, pstyle, psize);
                        if (st->preedit_font) {
                            st->preedit_font->style = pstyle;
                            st->preedit_font->size = psize;
                        }
                    }
                    {
                        int w, h;
                        if (SDL_GetWindowSizeInPixels(st->window, &w, &h))
                            sdl_create_surface(s, w, h);
                    }
                    need_expose = 1;
                }
            }
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
            if (ev.window.windowID == SDL_GetWindowID(st->window))
                need_expose = 1;
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            if (st->has_preedit) {
                st->has_preedit = 0;
                st->preedit[0] = '\0';
                need_redraw = 1;
            }
            break;
        case SDL_EVENT_TEXT_EDITING:
            if (ev.edit.windowID == SDL_GetWindowID(st->window)) {
                if (ev.edit.text && *ev.edit.text) {
                    pstrcpy(st->preedit, sizeof(st->preedit), ev.edit.text);
                    st->has_preedit = 1;
                } else {
                    st->preedit[0] = '\0';
                    st->has_preedit = 0;
                }
                need_redraw = 1;
            }
            break;
        case SDL_EVENT_TEXT_INPUT: {
            const char *p;

            if (st->has_preedit) {
                st->has_preedit = 0;
                st->preedit[0] = '\0';
                need_redraw = 1;
            }
            if (st->suppress_text_input) {
                st->suppress_text_input = 0;
                break;
            }
            p = ev.text.text;
            while (p && *p) {
                const char *p1 = p;
                char32_t cc = utf8_decode(&p);
                if (p == p1)
                    break;
                if (cc == '\r' || cc == '\n')
                    cc = KEY_RET;
                else if (cc == '\t')
                    cc = KEY_TAB;
                sdl_send_key(s, cc);
            }
            break;
        }
        case SDL_EVENT_KEY_DOWN: {
            SDL_Keycode keycode = ev.key.key;
            SDL_Keymod mod = ev.key.mod;
            int key, state, special;

            state = sdl_key_state(mod);
#ifndef CONFIG_DARWIN
            /* Super is normally a desktop shortcut modifier: do not turn
             * Super+key combos into text. */
            if (mod & SDL_KMOD_GUI) {
                st->suppress_text_input = 1;
                break;
            }
#endif
            special = sdl_special_key(keycode);
            if (special >= 0) {
                st->suppress_text_input = 0;
                sdl_send_key(s, get_modified_key(special, state));
                break;
            }
            if (mod & SDL_KMOD_MODE) {
                st->suppress_text_input = 0;
                break;
            }
            if (!(mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI))) {
                if (!st->text_input_active) {
                    SDL_Keycode k = SDL_GetKeyFromScancode(ev.key.scancode,
                                                           mod, true);

                    if (k >= ' ' && k != 0x7f && k < 0x40000000) {
                        st->suppress_text_input = 1;
                        sdl_send_key(s, get_modified_key((int)k,
                                                         state & ~KEY_STATE_SHIFT));
                    } else {
                        st->suppress_text_input = 0;
                    }
                } else {
                    st->suppress_text_input = 0;
                }
                break;
            }
            key = (int)keycode;
            if (key >= 0x40000000) {
                st->suppress_text_input = 0;
                break;
            }
            if (key >= 'A' && key <= 'Z')
                key += 'a' - 'A';
            state &= ~KEY_STATE_SHIFT;
            st->suppress_text_input = 1;
            sdl_send_key(s, get_modified_key(key, state));
            break;
        }
        case SDL_EVENT_MOUSE_MOTION:
            sdl_send_motion(s, ev.motion.x, ev.motion.y, SDL_GetModState());
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP: {
            int button = 0;
            switch (ev.button.button) {
            case SDL_BUTTON_LEFT:   button = QE_BUTTON_LEFT; break;
            case SDL_BUTTON_MIDDLE: button = QE_BUTTON_MIDDLE; break;
            case SDL_BUTTON_RIGHT:  button = QE_BUTTON_RIGHT; break;
            default: break;
            }
            if (button) {
                sdl_send_button(s,
                    ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN ?
                    QE_BUTTON_PRESS_EVENT : QE_BUTTON_RELEASE_EVENT,
                    ev.button.x, ev.button.y, button, SDL_GetModState());
            }
            break;
        }
        case SDL_EVENT_MOUSE_WHEEL: {
            int up = ev.wheel.y > 0;
            int down = ev.wheel.y < 0;
            if (up || down) {
                sdl_send_button(s, QE_BUTTON_PRESS_EVENT,
                                ev.wheel.mouse_x, ev.wheel.mouse_y,
                                up ? QE_WHEEL_UP : QE_WHEEL_DOWN,
                                SDL_GetModState());
            }
            break;
        }
        default:
            break;
        }
    }
    if (need_expose) {
        QEEvent ev1;

        qe_event_clear(&ev1);
        ev1.expose_event.type = QE_EXPOSE_EVENT;
        qe_handle_event(s->qs, &ev1);
    }
    if (need_redraw && st->window)
        qe_display(s->qs);
}

static void sdl_event_timer(void *opaque)
{
    QEditScreen *s = opaque;
    SDLState *st = s->priv_data;

    if (!st || !st->window)
        return;
    sdl_handle_events(s);
    if (st->window)
        st->timer = url_add_timer(s->qs->up, SDL_EVENT_POLL_INTERVAL, s,
                                  sdl_event_timer);
}


static int sdl_dpy_bmp_alloc(QEditScreen *s, QEBitmap *b)
{
    SDLBitmap *sb;
    int w = b->width, h = b->height;

    (void)s;
    if (w <= 0 || h <= 0 || (long long)w * h * 4 > INT_MAX)
        return -1;
    sb = qe_mallocz(SDLBitmap);
    if (!sb)
        return -1;
    sb->data = qe_malloc_array(unsigned char, (size_t)w * h * 4);
    if (!sb->data) {
        qe_free(&sb);
        return -1;
    }
    sb->pitch = w * 4;
    b->priv_data = sb;
    b->format = QEBITMAP_FORMAT_RGBA32;
    return 0;
}

static void sdl_dpy_bmp_free(QEditScreen *s, QEBitmap *b)
{
    SDLBitmap *sb = b->priv_data;

    (void)s;
    if (!sb)
        return;
    qe_free(&sb->data);
    qe_free(&b->priv_data);
}

static void sdl_dpy_bmp_lock(QEditScreen *s, QEBitmap *b, QEPicture *pict,
                             int x1, int y1, int w1, int h1)
{
    SDLBitmap *sb = b->priv_data;

    (void)s;
    memset(pict, 0, sizeof(*pict));
    if (!sb)
        return;
    pict->width = w1;
    pict->height = h1;
    pict->format = b->format;
    pict->data[0] = sb->data + y1 * sb->pitch + x1 * 4;
    pict->linesize[0] = sb->pitch;
}

static void sdl_dpy_bmp_unlock(QEditScreen *s, QEBitmap *b)
{
    (void)s;
    (void)b;
}

static void sdl_dpy_bmp_draw(QEditScreen *s, QEBitmap *b,
                             int dst_x, int dst_y, int dst_w, int dst_h,
                             qe__unused__ int offset_x, qe__unused__ int offset_y,
                             qe__unused__ int flags)
{
    SDLState *st = s->priv_data;
    SDLBitmap *sb = b->priv_data;
    SDL_Surface *tmp;
    SDL_Rect dstrect;

    if (!st || !st->surface || !sb)
        return;
    if (dst_w <= 0) dst_w = b->width;
    if (dst_h <= 0) dst_h = b->height;
    tmp = SDL_CreateSurfaceFrom(b->width, b->height, SDL_PIXELFORMAT_ARGB8888,
                                sb->data, sb->pitch);
    if (!tmp)
        return;
    SDL_SetSurfaceBlendMode(tmp, SDL_BLENDMODE_BLEND);
    dstrect.x = dst_x;
    dstrect.y = dst_y;
    dstrect.w = dst_w;
    dstrect.h = dst_h;
    SDL_BlitSurfaceScaled(tmp, NULL, st->surface, &dstrect,
                          SDL_SCALEMODE_LINEAR);
    SDL_DestroySurface(tmp);
}

static int sdl_dpy_draw_picture(QEditScreen *s,
                                int dst_x, int dst_y, int dst_w, int dst_h,
                                const QEPicture *ip0,
                                int src_x, int src_y, int src_w, int src_h,
                                int flags)
{
    SDLState *st = s->priv_data;
    QEPicture *ip1 = NULL;
    const QEPicture *ip = ip0;
    SDL_Surface *tmp;
    SDL_Rect srcrect, dstrect;

    if (!st || !st->surface || !ip || dst_w <= 0 || dst_h <= 0
    ||  src_w <= 0 || src_h <= 0)
        return 1;
    srcrect.x = src_x;
    srcrect.y = src_y;
    srcrect.w = src_w;
    srcrect.h = src_h;
    if (ip->format != QEBITMAP_FORMAT_RGBA32
    ||  src_w != dst_w || src_h != dst_h) {
        ip1 = qe_create_picture(dst_w, dst_h, QEBITMAP_FORMAT_RGBA32, 0);
        if (!ip1)
            return 2;
        if (qe_picture_copy(ip1, 0, 0, dst_w, dst_h,
                            ip0, src_x, src_y, src_w, src_h, flags)) {
            qe_free_picture(&ip1);
            return 3;
        }
        ip = ip1;
        srcrect.x = srcrect.y = 0;
        srcrect.w = dst_w;
        srcrect.h = dst_h;
    }
    tmp = SDL_CreateSurfaceFrom(ip->width, ip->height,
                                SDL_PIXELFORMAT_ARGB8888,
                                ip->data[0], ip->linesize[0]);
    if (!tmp) {
        qe_free_picture(&ip1);
        return 4;
    }
    SDL_SetSurfaceBlendMode(tmp, SDL_BLENDMODE_BLEND);
    dstrect.x = dst_x;
    dstrect.y = dst_y;
    dstrect.w = dst_w;
    dstrect.h = dst_h;
    SDL_BlitSurface(tmp, &srcrect, st->surface, &dstrect);
    SDL_DestroySurface(tmp);
    qe_free_picture(&ip1);
    return 0;
}

static QEDisplay sdl_dpy = {
    "sdl", 1, 1,
    sdl_dpy_probe,
    sdl_dpy_init,
    sdl_dpy_close,
    sdl_dpy_flush,
    sdl_dpy_is_user_input_pending,
    sdl_dpy_fill_rectangle,
    sdl_dpy_xor_rectangle,
    sdl_dpy_open_font,
    sdl_dpy_close_font,
    sdl_dpy_text_metrics,
    sdl_dpy_draw_text,
    sdl_dpy_set_clip,
    sdl_dpy_selection_activate,
    sdl_dpy_selection_request,
    NULL, /* dpy_invalidate */
    NULL, /* dpy_cursor_at */
    sdl_dpy_bmp_alloc,
    sdl_dpy_bmp_free,
    sdl_dpy_bmp_draw,
    sdl_dpy_bmp_lock,
    sdl_dpy_bmp_unlock,
    sdl_dpy_draw_picture,
    sdl_dpy_full_screen,
    NULL, /* dpy_describe */
    sdl_dpy_sound_bell,
    NULL, /* dpy_suspend */
    qe_dpy_error, /* dpy_error */
    NULL, /* next */
};

static CmdLineOptionDef cmd_options[] = {
    CMD_LINE_STRING("", "sdl-geometry", "WxH", &sdl_geometry_str,
                    "set SDL window size"),
    CMD_LINE_STRING("", "sdl-scale", "SCALE", &sdl_scale_str,
                    "override SDL display scale factor"),
    CMD_LINE_INT_ARG("", "sdl-font-size", "ptsize", &sdl_font_ptsize,
                     "set SDL default font size"),
    CMD_LINE_LINK()
};

static int sdl_init(QEmacsState *qs)
{
    qe_register_cmd_line_options(qs, cmd_options);
    if (force_tty)
        return 0;
    return qe_register_display(qs, &sdl_dpy);
}

qe_module_init(sdl_init);
