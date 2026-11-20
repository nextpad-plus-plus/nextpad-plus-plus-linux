#ifndef SPELL_H
#define SPELL_H

#include <gtk/gtk.h>
#include "npp_menu.h"

/* npplnx-8pu.4 — 30 is the Windows/macOS spell slot and is host-free
 * today; 8 was shared with smart highlight (mutual clearing, swapped
 * right-click suggestions — runtime-confirmed). NOTE: 30 sits inside the
 * CURRENT plugin-allocator pool (9..30); the pool shrinks to 9..20 with
 * the .12 layout move, and .7 caps it meanwhile. */
#define SPELL_INDICATOR  30  /* Scintilla indicator slot used for misspellings */

void     spell_init(GtkWidget *window);
void     spell_on_sci_created(GtkWidget *sci);
void     spell_schedule_check(GtkWidget *sci);
void     spell_check_document(GtkWidget *sci);
void     spell_set_enabled(gboolean enabled);
gboolean spell_is_enabled(void);

/* Called from editor.c on right-click to append suggestion menu items. */
void spell_populate_context_menu(GtkWidget *sci, NppMenu *menu, int x, int y);

#endif /* SPELL_H */
