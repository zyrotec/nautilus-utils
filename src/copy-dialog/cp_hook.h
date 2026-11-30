/* Copy dialog hook (PLAN.md §15.2): **unsupported**, uses Files' private actions. Takes over Files' Paste, Paste Into
 * Folder, Copy to… and Move to… (menus and shortcuts) and hands them to the copy process. */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Starts taking over (idempotent). FALSE if the copy process wasn't found (then Files keeps doing it itself). */
gboolean    cp_hook_install   (void);
/* Stops; Files' own handlers are never left blocked. Safe when not installed. */
void        cp_hook_uninstall (void);
gboolean    cp_hook_active    (void);
const char *cp_hook_helper    (void); /* borrowed, NULL if none or off */

G_END_DECLS
