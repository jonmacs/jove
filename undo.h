/**************************************************************************
 * This program is Copyright (C) 1986-2002 by Jonathan Payne.  JOVE is    *
 * provided by Jonathan and Jovehacks without charge and without          *
 * warranty.  You may copy, modify, and/or distribute JOVE, provided that *
 * this notice is included in all the source files and documentation.     *
 **************************************************************************/

/* Undo/redo support.  See undo.c for the design.
 *
 * struct undo_rec is opaque to everyone but undo.c; the buffer just
 * holds two stacks of them (b_undo and b_redo, declared in buf.h).
 */

/* a logical-clock tick, bumped once per command (in cmd_sync) so that
 * undo can tell consecutive self-inserts apart from typing interrupted
 * by an intervening command.
 */
extern long	UndoClock;

/* recording hooks, called by the editing primitives.  They are no-ops
 * while undo is replaying (see undo_suspend) so that undo/redo do not
 * record their own work.
 *
 * undo_ins:  text from (sl,sc) to (el,ec) was just inserted.
 * undo_del:  text from (sl,sc) to (el,ec) is ABOUT to be deleted
 *            (call before destroying it -- it gets squirreled away).
 */
extern void
	undo_ins(LinePtr sl, int sc, LinePtr el, int ec),
	undo_del(LinePtr sl, int sc, LinePtr el, int ec),
	undo_suspend(void),
	undo_resume(void),
	undo_clear(Buffer *b);

/* Commands: */
extern void
	Undo(void),
	Redo(void);
