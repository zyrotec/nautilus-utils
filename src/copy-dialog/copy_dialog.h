/* Feature 8 — Copy dialog (PLAN.md §15): Files' copies and moves in our own copy process. */
#pragma once

#include <glib-object.h>

G_BEGIN_DECLS

void         cp_feature_initialize (GTypeModule *module);
void         cp_feature_shutdown   (void);
const GType *cp_feature_list_types (int *num_types);

G_END_DECLS
