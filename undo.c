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
 * A third kind, UR_LINE, is for commands that rewrite a line in place (case
 * changes, transpose-lines, replace).  It holds the disk address of the line's
 * other contents; undo and redo just exchange the two.
 *
 * All records made by one command carry the same ur_group and are undone and
 * redone together, so e.g. filling a paragraph or upcasing a region is one step.
 *
 * A command that changes a buffer without using the editing primitives must
 * call one of the recording hooks itself (see undo.h).  If it does not, modify()
 * notices and the buffer is never taken to be back in its saved state, but
 * undoing older changes may put text in the wrong place.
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
#define UR_LINE	3	/* contents of one line were replaced */

#define MAXUNDO	200	/* keep at most this many steps (commands) */

struct undo_rec {
	struct undo_rec	*ur_prev;	/* next-older record on this stack */
	long	ur_id;			/* unique id, identifies a history position */
	int	ur_kind;		/* UR_INS, UR_DEL or UR_LINE */
	long	ur_line;		/* anchor: line number of start */
	int	ur_char;		/* anchor: column of start */
	long	ur_eline;		/* UR_INS: line number of end */
	int	ur_echar;		/* UR_INS: column of end */
	LinePtr	ur_text;		/* UR_DEL: detached copy of deleted text */
	daddr	ur_dline;		/* UR_LINE: the other contents */
	long	ur_group;		/* records of one command share this */
	LinePtr	ur_eptr;		/* transient: live end line, for coalescing */
	long	ur_clock;		/* UndoClock when last touched */
	jbool	ur_coalesce;		/* may a contiguous insert extend this? */
	const char	*ur_name;	/* command name, for the echo area */
};

long	UndoClock = 0;		/* bumped once per command, see cmd_sync() */

private long	UndoNextId = 0;	/* dispenses unique, increasing record ids;
				 * id 0 is reserved for the position
				 * before any record */

private long	UndoGroup = 0;	/* current undo step, see undo_boundary() */

private LinePtr	near_line = NULL;	/* see line_num() */
private long	near_num;

private int	undo_active = 0;	/* >0 while we are replaying or otherwise
					 * suppressing recording (nestable) */

/* The id at the current (top of undo stack) history position; b_undobase if
 * undone all the way (0 unless old records have been trimmed).  A buffer is
 * "modified" exactly when this differs from the position that was current when
 * it was last saved (b_savedseq).  Identifying the clean point by id -- rather than by a
 * per-record flag -- gets the awkward cases right: save partway through the
 * history, then undo back PAST the save point, and the buffer correctly
 * reads as modified again.
 */
private long
topid(Buffer *b)
{
	return (b->b_undo != NULL)? b->b_undo->ur_id : b->b_undobase;
}

/* Recompute b_modified from the undo position vs. the last-saved position. */
private void
resync_modified(Buffer *b)
{
	jbool	want = (topid(b) != b->b_savedseq);

	if (b->b_modified != want) {
		b->b_modified = want;
		UpdModLine = YES;
	}
}

/* Remember that the buffer's current history position is its saved state.
 * Called from unmodify() whenever the buffer becomes clean (save, or the
 * not-modified command).
 */
void
undo_mark_saved(Buffer *b)
{
	b->b_savedseq = topid(b);
	if (b->b_undo != NULL)
		b->b_undo->ur_coalesce = NO;	/* later typing is a new position */
}

/* The buffer is being changed.  Called from modify(), so every change gets
 * here; the primitives that record their work suspend us around modify().
 * Anything else is not in the history, so undoing can no longer get back to the
 * saved text: make the saved position unreachable until the buffer is next saved.
 */
void
undo_untracked(Buffer *b)
{
	if (!undo_active)
		b->b_savedseq = -1;
}

/* Called between commands.  If a command was aborted by complain() while
 * recording was suspended, turn recording back on; part of its work may have
 * been done without being recorded.
 */
void
undo_reset(void)
{
	near_line = NULL;
	UndoGroup += 1;
	if (undo_active) {
		undo_active = 0;
		if (curbuf != NULL)
			undo_untracked(curbuf);
	}
}

/* Line number <-> LinePtr, remembering the last answer so that a command which
 * touches many lines in order (e.g. replace-string) does not start from the top
 * of the buffer for each one.  The memory is only trusted until the next
 * change that might add or remove lines, or the next command.
 */
private long
line_num(LinePtr l)
{
	long	n = -1;

	if (near_line != NULL && (n = LinesTo(near_line, l)) != -1)
		n += near_num;
	else
		n = LinesTo(curbuf->b_first, l);
	near_line = l;
	near_num = n;
	return n;
}

private LinePtr
num_line(long n)
{
	near_line = (near_line != NULL)
		? next_line(near_line, n - near_num)
		: next_line(curbuf->b_first, n);
	near_num = n;
	return near_line;
}

/* Changes recorded from here on are a separate undo step, and typing in the
 * current buffer does not extend what was inserted before.
 */
void
undo_boundary(void)
{
	near_line = NULL;
	UndoGroup += 1;
	if (curbuf != NULL && curbuf->b_undo != NULL)
		curbuf->b_undo->ur_coalesce = NO;
}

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
	b->b_savedseq = b->b_undobase = 0;	/* empty history == clean */
}

/* Drop the oldest undo records so the stack never grows past MAXUNDO. */
private void
trim(Buffer *b)
{
	struct undo_rec	*p = b->b_undo;
	int	n = 1;

	if (p == NULL || p->ur_prev == NULL || p->ur_group == p->ur_prev->ur_group)
		return;		/* no new step, so no need to count */
	while (p->ur_prev != NULL && n < MAXUNDO) {
		if (p->ur_group != p->ur_prev->ur_group)
			n += 1;
		p = p->ur_prev;
	}
	/* never split a step */
	while (p->ur_prev != NULL && p->ur_group == p->ur_prev->ur_group)
		p = p->ur_prev;
	if (p->ur_prev != NULL) {
		struct undo_rec	*old = p->ur_prev;

		p->ur_prev = NULL;
		b->b_undobase = old->ur_id;	/* as far back as undo can now go */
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
	inv->ur_id = rec->ur_id;	/* same history position, so the saved
					 * point is still recognised after a
					 * redo crosses it */
	inv->ur_name = rec->ur_name;
	inv->ur_group = rec->ur_group;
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

	if (rec->ur_kind == UR_LINE) {
		/* exchange the line's contents with the saved ones */
		lsave();
		l1 = num_line(rec->ur_line);
		inv->ur_kind = UR_LINE;
		inv->ur_dline = l1->l_dline & ~DDIRTY;
		l1->l_dline = rec->ur_dline;
		makedirty(l1);
		if (l1 == curline)
			getDOT();	/* linebuf is out of date */
		DotTo(l1, udchar(l1, rec->ur_char));
		modify();
		undo_resume();
		return inv;
	}
	near_line = NULL;	/* lines may come and go */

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
	long	group;

	rec = *stkp;
	if (rec == NULL)
		complain("[Nothing to %s]", dir);
		/* NOTREACHED */

	nm = (rec->ur_name != NULL)? rec->ur_name : "change";
	group = rec->ur_group;
	near_line = NULL;

	do {	/* everything the command did */
		*stkp = rec->ur_prev;
		inv = apply(rec);
		inv->ur_prev = *otherp;
		*otherp = inv;
		if (rec->ur_text != NULL)
			lfreelist(rec->ur_text);
		free(rec);
	} while ((rec = *stkp) != NULL && rec->ur_group == group);

	resync_modified(curbuf);	/* clean again if we are back at the saved point */
	s_mess("[%s: %s]", dir, nm);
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

	near_line = NULL;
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
	rec->ur_id = ++UndoNextId;
	rec->ur_kind = UR_INS;
	rec->ur_line = LinesTo(curbuf->b_first, sl);
	rec->ur_char = sc;
	rec->ur_eline = LinesTo(curbuf->b_first, el);
	rec->ur_echar = ec;
	rec->ur_eptr = el;
	rec->ur_text = NULL;
	rec->ur_coalesce = (sl == el
		&& (top == NULL || top->ur_group != UndoGroup))? YES : NO;
	rec->ur_clock = UndoClock;
	rec->ur_group = UndoGroup;
	rec->ur_name = cmd_name();
	rec->ur_prev = curbuf->b_undo;
	curbuf->b_undo = rec;
	trim(curbuf);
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

	near_line = NULL;
	text = udcopy(sl, sc, el, ec);
	if (text == NULL)
		return;

	free_stack(&curbuf->b_redo);

	rec = (struct undo_rec *) emalloc(sizeof *rec);
	rec->ur_id = ++UndoNextId;
	rec->ur_kind = UR_DEL;
	rec->ur_line = LinesTo(curbuf->b_first, sl);
	rec->ur_char = sc;
	rec->ur_eline = 0;
	rec->ur_echar = 0;
	rec->ur_eptr = NULL;
	rec->ur_text = text;
	rec->ur_coalesce = NO;
	rec->ur_clock = UndoClock;
	rec->ur_group = UndoGroup;
	rec->ur_name = cmd_name();
	rec->ur_prev = curbuf->b_undo;
	curbuf->b_undo = rec;
	trim(curbuf);
}

/* Line l is about to have its contents replaced in place.  Once per line per
 * command is enough; consecutive calls for the same line are cheap.
 */
void
undo_line(LinePtr l)
{
	struct undo_rec	*rec;
	long	num;

	if (undo_active || curbuf == NULL)
		return;

	num = line_num(l);
	rec = curbuf->b_undo;
	if (rec != NULL && rec->ur_kind == UR_LINE
	&& rec->ur_group == UndoGroup && rec->ur_line == num)
		return;		/* already have the original */

	if (l == curline)
		lsave();	/* commit any pending edit first */

	free_stack(&curbuf->b_redo);

	rec = (struct undo_rec *) emalloc(sizeof *rec);
	rec->ur_id = ++UndoNextId;
	rec->ur_kind = UR_LINE;
	rec->ur_line = num;
	rec->ur_char = (l == curline)? curchar : 0;
	rec->ur_eline = 0;
	rec->ur_echar = 0;
	rec->ur_eptr = NULL;
	rec->ur_text = NULL;
	rec->ur_dline = l->l_dline & ~DDIRTY;
	rec->ur_coalesce = NO;
	rec->ur_clock = UndoClock;
	rec->ur_group = UndoGroup;
	rec->ur_name = cmd_name();
	rec->ur_prev = curbuf->b_undo;
	curbuf->b_undo = rec;
	trim(curbuf);
}
