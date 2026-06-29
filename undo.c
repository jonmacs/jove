/**************************************************************************
 * This program is Copyright (C) 1986-2002 by Jonathan Payne.  JOVE is    *
 * provided by Jonathan and Jovehacks without charge and without          *
 * warranty.  You may copy, modify, and/or distribute JOVE, provided that *
 * this notice is included in all the source files and documentation.     *
 **************************************************************************/

/* Undo/redo.
 *
 * The model is a per-buffer change-log of insertions and deletions
 * (the way GNU Emacs does it), rather than full snapshots.  Each
 * recorded change is one of:
 *
 *	UR_INS	text was inserted, spanning [start .. end].
 *		To undo: delete that span again (and remember what came
 *		out, so we can redo).
 *
 *	UR_DEL	text was deleted at `start'.
 *		To undo: re-insert the saved copy at `start'.
 *
 * Undo and redo are perfectly symmetric: applying a record produces the
 * opposite record, which is pushed onto the other stack.  Replaying is
 * done with the ordinary editing primitives (reg_delete and DoYank), so
 * undo gets line-splicing, mark fixup and redisplay for free -- and is
 * exactly as correct as a real edit.  While we replay we set undo_active
 * so those primitives don't record our own work as new changes.
 *
 * Anchors are stored as line NUMBERS (offset from b_first), not as
 * LinePtrs.  Under strictly linear undo/redo, when we come to apply a
 * record the buffer is back in the state it had when the record was made,
 * so the Nth line is the right line -- whereas the original line OBJECTS
 * may have been freed and re-created by intervening undo steps, which
 * would leave a raw LinePtr dangling.  Resolving a number is O(lines),
 * which is fine for an undo command; for the hot path (a run of
 * self-inserts) we coalesce into a single record and keep a transient
 * LinePtr so contiguous typing is recognised in O(1).
 *
 * The deleted text saved in a UR_DEL record is a detached list of line
 * descriptors, just like a kill-ring entry.  Because the tmp file is
 * append-only and never garbage-collected, the disk addresses it holds
 * stay valid for as long as we keep the record.
 *
 * Coverage (v1): self-insert typing, newline, single-character delete,
 * string insertion, yank/yank-pop, and every region kill/delete (all the
 * commands that funnel through insert_c/LineInsert/ins_str/DoYank/
 * reg_delete/del_char).  Commands that rewrite linebuf in place without
 * going through those primitives (e.g. delete-white-space, case-region,
 * transpose) are simply not undoable yet: nothing is recorded for them,
 * so undo skips over them rather than corrupting anything.
 */

#include "jove.h"
#include "io.h"
#include "disp.h"
#include "delete.h"
#include "insert.h"
#include "move.h"
#include "fmt.h"
#include "undo.h"

#define UR_INS	1	/* text was inserted */
#define UR_DEL	2	/* text was deleted */

#define MAXUNDO	200	/* keep at most this many records per stack */

struct undo_rec {
	struct undo_rec	*ur_prev;	/* next-older record on this stack */
	int	ur_kind;		/* UR_INS or UR_DEL */
	long	ur_line;		/* anchor: line number of start */
	int	ur_char;		/* anchor: column of start */
	long	ur_eline;		/* UR_INS: line number of end */
	int	ur_echar;		/* UR_INS: column of end */
	LinePtr	ur_text;		/* UR_DEL: detached copy of deleted text */
	LinePtr	ur_eptr;		/* transient: live end line, for coalescing */
	long	ur_clock;		/* UndoClock when last touched */
	jbool	ur_coalesce;		/* may a contiguous insert extend this? */
	const char	*ur_name;	/* command name, for the echo area */
};

long	UndoClock = 0;		/* bumped once per command, see cmd_sync() */

private int	undo_active = 0;	/* >0 while we are replaying or otherwise
					 * suppressing recording (nestable) */

void
undo_suspend(void)
{
	undo_active += 1;
}

void
undo_resume(void)
{
	if (undo_active > 0)
		undo_active -= 1;
}

private void
free_stack(struct undo_rec **stkp)
{
	struct undo_rec	*p,
					*nx;

	for (p = *stkp; p != NULL; p = nx) {
		nx = p->ur_prev;
		if (p->ur_text != NULL)
			lfreelist(p->ur_text);
		free(p);
	}
	*stkp = NULL;
}

void
undo_clear(Buffer *b)
{
	free_stack(&b->b_undo);
	free_stack(&b->b_redo);
}

/* Drop the oldest records so a stack never grows past MAXUNDO. */
private void
trim(struct undo_rec **stkp)
{
	struct undo_rec	*p = *stkp;
	int	n = 1;

	if (p == NULL)
		return;
	while (p->ur_prev != NULL && n < MAXUNDO) {
		p = p->ur_prev;
		n += 1;
	}
	if (p->ur_prev != NULL) {
		struct undo_rec	*old = p->ur_prev;

		p->ur_prev = NULL;
		free_stack(&old);
	}
}

/* clamp a saved column to the (possibly changed) line it lands on */
private int
udchar(LinePtr l, int c)
{
	int	len = length(l);

	if (c < 0)
		return 0;
	return (c > len)? len : c;
}

/* Make an owned, detached copy of the text in [l1,c1 .. l2,c2], in the
 * same shape DoYank() expects (first line is the leading fragment, last
 * line the trailing fragment).  Only disk addresses are stored, so this
 * is cheap regardless of how much text it spans.
 */
private LinePtr
udcopy(LinePtr l1, int c1, LinePtr l2, int c2)
{
	LinePtr	head = NULL,
		prev = NULL,
		node,
		lp;
	int	from,
		to,
		len;

	lsave();	/* commit any pending edit on the current line */

	for (lp = l1; lp != NULL; lp = lp->l_next) {
		(void) ltobuf(lp, genbuf);
		len = strlen(genbuf);
		from = (lp == l1)? c1 : 0;
		to = (lp == l2)? c2 : len;
		if (to > len)
			to = len;
		if (from > to)
			from = to;
		genbuf[to] = '\0';

		node = nbufline();
		node->l_dline = jputline(&genbuf[from]);
		node->l_prev = prev;
		node->l_next = NULL;
		if (prev != NULL)
			prev->l_next = node;
		else
			head = node;
		prev = node;

		if (lp == l2)
			break;
	}
	return head;
}

private const char *
cmd_name(void)
{
	return (LastCmd != NULL && LastCmd->Name != NULL)? LastCmd->Name : "change";
}

/* Perform the inverse of `rec' and return a freshly allocated record
 * describing how to put things back (which the caller pushes onto the
 * opposite stack).
 */
private struct undo_rec *
apply(struct undo_rec *rec)
{
	struct undo_rec	*inv;
	LinePtr	l1,
		l2;
	int	c1,
		c2;

	inv = (struct undo_rec *) emalloc(sizeof *inv);
	inv->ur_name = rec->ur_name;
	inv->ur_text = NULL;
	inv->ur_eptr = NULL;
	inv->ur_coalesce = NO;
	inv->ur_clock = UndoClock;
	inv->ur_prev = NULL;
	inv->ur_line = rec->ur_line;
	inv->ur_char = rec->ur_char;
	inv->ur_eline = rec->ur_line;
	inv->ur_echar = rec->ur_char;

	undo_suspend();

	if (rec->ur_kind == UR_INS) {
		/* text was inserted; remove the span, keep it for the inverse */
		l1 = next_line(curbuf->b_first, rec->ur_line);
		c1 = udchar(l1, rec->ur_char);
		l2 = next_line(curbuf->b_first, rec->ur_eline);
		c2 = udchar(l2, rec->ur_echar);
		inv->ur_kind = UR_DEL;
		if (!(l1 == l2 && c1 == c2)) {
			DotTo(l1, c1);
			inv->ur_text = reg_delete(l1, c1, l2, c2);
			DotTo(l1, c1);
		}
	} else {
		/* text was deleted; re-insert the saved copy */
		l1 = next_line(curbuf->b_first, rec->ur_line);
		c1 = udchar(l1, rec->ur_char);
		DotTo(l1, c1);
		inv->ur_kind = UR_INS;
		if (rec->ur_text != NULL) {
			LinePtr	last = lastline(rec->ur_text);
			const Bufpos	*bp;

			bp = DoYank(rec->ur_text, 0, last, length(last),
				    l1, c1, curbuf);
			inv->ur_eline = LinesTo(curbuf->b_first, bp->p_line);
			inv->ur_echar = bp->p_char;
			SetDot(bp);
			lfreelist(rec->ur_text);
			rec->ur_text = NULL;
		}
	}

	undo_resume();
	return inv;
}

private void
do_undo(struct undo_rec **stkp, struct undo_rec **otherp, const char *dir)
{
	struct undo_rec	*rec,
			*inv;
	const char	*nm;

	rec = *stkp;
	if (rec == NULL)
		complain("[Nothing to %s]", dir);
		/* NOTREACHED */

	*stkp = rec->ur_prev;
	inv = apply(rec);
	inv->ur_prev = *otherp;
	*otherp = inv;

	nm = (rec->ur_name != NULL)? rec->ur_name : "change";
	s_mess("[%s: %s]", dir, nm);

	if (rec->ur_text != NULL)
		lfreelist(rec->ur_text);
	free(rec);
}

void
Undo(void)
{
	if (curbuf == NULL)
		return;
	do_undo(&curbuf->b_undo, &curbuf->b_redo, "Undo");
}

void
Redo(void)
{
	if (curbuf == NULL)
		return;
	do_undo(&curbuf->b_redo, &curbuf->b_undo, "Redo");
}

void
undo_ins(LinePtr sl, int sc, LinePtr el, int ec)
{
	struct undo_rec	*rec,
			*top;

	if (undo_active || curbuf == NULL)
		return;
	if (sl == el && sc == ec)
		return;		/* nothing was inserted */

	free_stack(&curbuf->b_redo);	/* a fresh edit kills the redo history */

	top = curbuf->b_undo;
	if (top != NULL && top->ur_coalesce && top->ur_kind == UR_INS
	&& top->ur_eptr == sl && top->ur_echar == sc && el == sl
	&& (UndoClock - top->ur_clock) <= 1)
	{
		/* extend the current run of typing into one undo step */
		top->ur_echar = ec;
		top->ur_eptr = el;
		top->ur_clock = UndoClock;
		return;
	}

	rec = (struct undo_rec *) emalloc(sizeof *rec);
	rec->ur_kind = UR_INS;
	rec->ur_line = LinesTo(curbuf->b_first, sl);
	rec->ur_char = sc;
	rec->ur_eline = LinesTo(curbuf->b_first, el);
	rec->ur_echar = ec;
	rec->ur_eptr = el;
	rec->ur_text = NULL;
	rec->ur_coalesce = (sl == el)? YES : NO;
	rec->ur_clock = UndoClock;
	rec->ur_name = cmd_name();
	rec->ur_prev = curbuf->b_undo;
	curbuf->b_undo = rec;
	trim(&curbuf->b_undo);
}

void
undo_del(LinePtr sl, int sc, LinePtr el, int ec)
{
	struct undo_rec	*rec;
	LinePtr	text;

	if (undo_active || curbuf == NULL)
		return;
	if (sl == el && sc == ec)
		return;		/* nothing to delete */

	text = udcopy(sl, sc, el, ec);
	if (text == NULL)
		return;

	free_stack(&curbuf->b_redo);

	rec = (struct undo_rec *) emalloc(sizeof *rec);
	rec->ur_kind = UR_DEL;
	rec->ur_line = LinesTo(curbuf->b_first, sl);
	rec->ur_char = sc;
	rec->ur_eline = 0;
	rec->ur_echar = 0;
	rec->ur_eptr = NULL;
	rec->ur_text = text;
	rec->ur_coalesce = NO;
	rec->ur_clock = UndoClock;
	rec->ur_name = cmd_name();
	rec->ur_prev = curbuf->b_undo;
	curbuf->b_undo = rec;
	trim(&curbuf->b_undo);
}
