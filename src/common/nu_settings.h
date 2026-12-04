/* Shared settings for all features (PLAN.md §9.2.3, §9.3): typed snapshot of the GSettings schema
 * io.github.zyrotec.NautilusUtils plus one coalesced "changed" notification per batch of key changes
 * (the settings dialog applies many keys at once). If the schema isn't installed, one warning is logged
 * and the built-in defaults (= behaviour before settings existed) are used.
 * GLib/GIO only (PLAN.md §4.2); main thread only. */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

#define NU_SETTINGS_SCHEMA_ID "io.github.zyrotec.NautilusUtils"

typedef enum
{
  NU_BAR_COLOUR_ACCENT   = 0,
  NU_BAR_COLOUR_CUSTOM   = 1,
  NU_BAR_COLOUR_GRADIENT = 2,
} NuBarColourMode;

typedef struct
{
  guint8 r, g, b;
} NuRgb;

/* Folder preview v2 (PLAN.md §11). Values equal the schema enums. */
typedef enum
{
  NU_PREVIEW_GRID    = 0,
  NU_PREVIEW_STACKED = 1,
} NuPreviewLayout;

typedef enum
{
  NU_DEPTH_NONE         = 0,
  NU_DEPTH_BLUR         = 1,
  NU_DEPTH_TRANSPARENCY = 2,
  NU_DEPTH_DARKEN       = 3,
} NuDepthEffect;

typedef enum
{
  NU_STACK_TOP    = 0,
  NU_STACK_CENTRE = 1,
  NU_STACK_BOTTOM = 2,
} NuStackPosition;

typedef enum
{
  NU_STACK_STEP_ONE   = 0,
  NU_STACK_STEP_THREE = 1,
} NuStackStep;

/* Folder icons by name (PLAN.md §12): one rule. Strings are owned by the settings service. */
typedef struct
{
  const char *name; /* Folder name to match exactly. */
  const char *icon; /* Icon file path (the stored copy). */
} NuIconRule;

#define NU_ICON_RULE_HISTORY_MAX 100

/* Folder views (PLAN.md §10). Values equal Nautilus' own view ids and zoom enums. */
typedef enum
{
  NU_VIEW_LIST = 1,
  NU_VIEW_GRID = 2,
} NuViewType;

#define NU_GRID_ZOOM_MAX 4 /* small, small-plus, medium, large, extra-large */
#define NU_LIST_ZOOM_MAX 2 /* small, medium, large */

/* One folder's view: its view type plus one icon size (zoom level) per view type. */
typedef struct
{
  NuViewType view;
  guint8     grid_zoom; /* 0 .. NU_GRID_ZOOM_MAX */
  guint8     list_zoom; /* 0 .. NU_LIST_ZOOM_MAX */
} NuFolderView;

/* Details pane v2 (PLAN.md §13.10). Values equal the schema enum. */
typedef enum
{
  NU_PANE_RIGHT  = 0,
  NU_PANE_BOTTOM = 1,
} NuPanePosition;

typedef enum
{
  NU_MEDIA_FIT_SHAPE = 0, /* the box takes the media's shape (snug) */
  NU_MEDIA_FIT_BOX   = 1, /* a fixed box; the media flush inside it */
} NuMediaFit;

/* Which groups of settings changed in one batch (bit flags for listeners). */
typedef enum
{
  NU_CHANGED_FOLDER_PREVIEW = 1 << 0, /* folder-preview-enabled */
  NU_CHANGED_SIDEBAR_DRIVES = 1 << 1, /* sidebar-drives-enabled */
  NU_CHANGED_BAR_COLOUR     = 1 << 2, /* bar-colour-mode, bar-colour, bar-gradient-* */
  NU_CHANGED_ROW_CONTENT    = 1 << 3, /* show-usage-bars, show-size-labels */
  NU_CHANGED_EJECT          = 1 << 4, /* eject-slide */
  NU_CHANGED_FOLDER_VIEWS   = 1 << 5, /* folder-views-enabled */
  NU_CHANGED_FV_GENERATION  = 1 << 6, /* folder-views-generation (Reset All) */
  NU_CHANGED_FV_DEFAULT     = 1 << 7, /* folder-views-default-*, folder-views-defaults-captured */
  NU_CHANGED_PREVIEW_STYLE  = 1 << 8, /* folder-preview-layout, -stack-step, -border*, -shadow, -rotation,
                                       * -keep-aspect, -depth-effect, -corner-radius, -fade, -view-*-radius,
                                       * -stack-padding, -stack-spacing, -border-width */
  NU_CHANGED_PREVIEW_ICONS  = 1 << 9, /* folder-preview-cycle, -folder-icon, -overlay-icon, -stack-position,
                                       * -stack-offset (nothing that changes the pictures themselves) */
  NU_CHANGED_FOLDER_ICONS   = 1 << 10, /* folder-icons-enabled, folder-icon-rules, folder-icon-rule-history */
  NU_CHANGED_DETAILS_PANE   = 1 << 11, /* details-pane-enabled */
  NU_CHANGED_DP_STATE       = 1 << 12, /* details-pane-visible, -width, -height (UI state) */
  NU_CHANGED_DP_LOOK        = 1 << 13, /* details-pane-position, -border, -margin, -padding, -radius,
                                        * -header-border, -custom-colour, -colour, -preview-*, -stack-* */
  NU_CHANGED_GIT            = 1 << 14, /* git-enabled, git-status-bar, git-ide, git-pane-git, git-history-graph,
                                        * git-bar-*, git-commit-tooltip, git-emblems */
  NU_CHANGED_NAV_BUTTONS    = 1 << 15, /* nav-buttons-enabled */
  NU_CHANGED_COPY_DIALOG    = 1 << 16, /* copy-dialog-enabled (the copy process reads its other keys itself) */
} NuChanged;

typedef struct
{
  gboolean        folder_preview_enabled;
  gboolean        sidebar_drives_enabled;
  NuBarColourMode bar_colour_mode;
  NuRgb           bar_colour;
  NuRgb           gradient_start;
  NuRgb           gradient_end;
  gboolean        show_usage_bars;
  gboolean        show_size_labels;
  gboolean        eject_slide;
  gboolean        folder_views_enabled;
  guint           folder_views_generation;
  NuFolderView    folder_views_default;
  gboolean        folder_views_defaults_captured;
  NuPreviewLayout preview_layout;
  gboolean        preview_cycle;
  NuStackStep     preview_stack_step;
  gboolean        preview_border;
  NuRgb           preview_border_colour;
  double          preview_border_width;    /* px at 64 × 64, 0.5 … 6 */
  gboolean        preview_shadow;
  gboolean        preview_rotation;
  gboolean        preview_keep_aspect;
  NuDepthEffect   preview_depth_effect;
  int             preview_corner_radius;   /* px at 64 × 64 */
  int             preview_fade;            /* % of the stack height, 0 = off */
  int             preview_view_top_radius; /* px at 64 × 64 */
  int             preview_view_bottom_radius;
  int             preview_stack_padding;   /* px at 64 × 64 */
  double          preview_stack_spacing;   /* px at 64 × 64, 0 … 8 (steps of 0.5 in the dialog) */
  NuStackPosition preview_stack_position;
  double          preview_stack_offset;    /* px at 64 × 64, positive = down, -16 … 16 */
  const char     *preview_folder_icon;  /* Never NULL ("" = theme icon); owned by the service, valid until
                                         * the next change notification or shutdown. */
  const char     *preview_overlay_icon; /* Never NULL ("" = none); same ownership. */
  gboolean        folder_icons_enabled;
  const NuIconRule *icon_rules;         /* n_icon_rules entries (NULL when 0); same ownership. */
  guint           n_icon_rules;
  const char *const *icon_rule_history; /* NULL-terminated, never NULL; same ownership. */
  gboolean        details_pane_enabled;
  gboolean        details_pane_visible;
  int             details_pane_width;   /* px, NU_DETAILS_PANE_WIDTH_MIN … _MAX */
  int             details_pane_height;  /* px, NU_DETAILS_PANE_HEIGHT_MIN … _MAX (bottom position) */
  NuPanePosition  details_pane_position;
  gboolean        details_pane_border;
  int             details_pane_margin;
  int             details_pane_padding;
  int             details_pane_radius;
  gboolean        details_pane_header_border;
  gboolean        details_pane_custom_colour;
  NuRgb           details_pane_colour;
  int             details_pane_preview_radius;
  int             details_pane_preview_margin;
  int             details_pane_icon_size;   /* px, 16 … 256, a multiple of 16 */
  NuMediaFit      details_pane_media_fit;
  gboolean        details_pane_title_centered;
  gboolean        details_pane_show_icon;
  gboolean        details_pane_preview_backdrop;
  NuDepthEffect   details_pane_stack_depth;
  gboolean        details_pane_stack_shadow;
  gboolean        details_pane_stack_rotation;
  gboolean        details_pane_stack_keep_aspect;
  int             details_pane_stack_fade;
  gboolean        details_pane_stack_card;
  gboolean        details_pane_stack_border;
  NuRgb           details_pane_stack_border_colour;
  double          details_pane_stack_border_width; /* px, 0.5 … 8 */
  int             details_pane_stack_corner_radius;
  gboolean        details_pane_stack_media_square;
  int             details_pane_stack_spacing;
  gboolean        git_enabled;
  gboolean        git_status_bar;
  const char     *git_ide;                  /* desktop ID or "" */
  gboolean        git_pane_git;
  gboolean        git_history_graph;
  gboolean        git_bar_border;
  gboolean        git_bar_custom_colour;
  NuRgb           git_bar_colour;
  gboolean        git_commit_tooltip;
  gboolean        git_emblems;
  gboolean        nav_buttons_enabled;
  gboolean        copy_dialog_enabled;
} NuConfig;

#define NU_DETAILS_PANE_WIDTH_MIN 260
#define NU_DETAILS_PANE_WIDTH_MAX 480
#define NU_DETAILS_PANE_HEIGHT_MIN 72
#define NU_DETAILS_PANE_HEIGHT_MAX 400

typedef void (*NuSettingsListener) (NuChanged changed, gpointer user_data);

/* Starts the settings service with the installed schema and the default backend (dconf).
 * Idempotent; pair with nu_settings_shutdown(). */
void nu_settings_init (void);

/* Same, with an explicit schema id and backend (NULL = default) — for tests. An unknown @schema_id behaves
 * like a missing schema (defaults + one warning). */
void nu_settings_init_full (const char       *schema_id,
                            GSettingsBackend *backend);

/* Disconnects everything, drops all listeners and pending notifications. Safe without init. */
void nu_settings_shutdown (void);

/* Current values. Borrowed pointer, valid until the next change notification or shutdown; without init
 * (or without schema) it points at the defaults. */
const NuConfig *nu_settings_get (void);

/* TRUE if the schema was found (settings can be changed and are persisted). */
gboolean nu_settings_available (void);

/* A new GSettings for the same schema/backend in delay-apply mode (for the settings dialog: changes stay
 * pending until g_settings_apply). Caller owns the returned ref; NULL if the schema isn't available. */
GSettings *nu_settings_new_delayed (void);

/* Calls @listener once per batch of changes (coalesced in an idle), with the changed groups.
 * Returns an id > 0 for nu_settings_remove_listener(). */
guint nu_settings_add_listener (NuSettingsListener listener,
                                gpointer           user_data);

/* Removes a listener; unknown or 0 ids are ignored. */
void nu_settings_remove_listener (guint id);

/* Parses "#rrggbb" (case-insensitive). Returns FALSE and leaves @out untouched on anything else. */
gboolean nu_rgb_parse (const char *text,
                       NuRgb      *out);

/* "#rrggbb" (lower case). Caller owns the returned string (g_free). */
char *nu_rgb_to_string (NuRgb rgb);

/* TRUE if @v holds a known view type and in-range zoom levels. */
gboolean nu_folder_view_valid (const NuFolderView *v);

/* One-time copy of Files' default into folder-views-default-* (PLAN.md §10.1.1): writes @files_default and
 * sets folder-views-defaults-captured, unless that is already set. An invalid @files_default is replaced by
 * the built-in default. Returns TRUE if it wrote; FALSE if already captured or without schema. */
gboolean nu_settings_capture_folder_view_default (const NuFolderView *files_default);

/* "Reset All Folder Views" (PLAN.md §10.1.3): increments folder-views-generation right away (not a pending
 * dialog setting). Returns FALSE without schema. */
gboolean nu_settings_reset_folder_views (void);

/* Adds @names (NULL-terminated; empty and duplicate names skipped) to folder-icon-rule-history right away
 * (not a pending dialog setting), keeping the newest NU_ICON_RULE_HISTORY_MAX. Returns FALSE without
 * schema or if nothing was added. */
gboolean nu_settings_remember_icon_rule_names (const char *const *names);

/* Details pane UI state (PLAN.md §13.4), written right away (not a pending dialog setting); @width is
 * clamped to the schema range. Only changed keys are written. Returns FALSE without schema. */
gboolean nu_settings_set_details_pane_state (gboolean visible,
                                             int      width);

/* Details pane height at the bottom (PLAN.md §13.10), UI state written right away; clamped. FALSE without
 * schema. */
gboolean nu_settings_set_details_pane_height (int height);

/* The details pane's Details | Git choice (UI state, kept as the user leaves it). */
gboolean nu_settings_set_git_pane_git (gboolean git);

/* The built-in defaults (static, never freed). */
const NuConfig *nu_settings_defaults (void);

G_END_DECLS
