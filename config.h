/* See LICENSE for license details. */
/* Notify - configuration */

/* Default colors */
static const char *border_color = "#1d9bf0";     /* blue */
static const char *bg_color     = "#00050f";      /* abyss black */
static const char *fg_color     = "#ffffff";      /* white */

/* Font */
static const char *font_name = "monospace";
static const int font_size   = 22;

/* Geometry */
static const int border_width = 2;
static const int margin       = 10;
static const int padding      = 8;
static const int toast_gap    = 6;

/* Behavior */
static const int display_ms   = 5000;            /* auto-dismiss after 5s */

/* Limits */
#define MAX_TOASTS 8
#define MAX_LINES  16
#define MAX_MSG    512
