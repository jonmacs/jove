/**************************************************************************
 * This program is Copyright (C) 1986-2002 by Jonathan Payne.  JOVE is    *
 * provided by Jonathan and Jovehacks without charge and without          *
 * warranty.  You may copy, modify, and/or distribute JOVE, provided that *
 * this notice is included in all the source files and documentation.     *
 **************************************************************************/

#include "jove.h"
#include "disp.h"
#include "case.h"
#include "undo.h"
#include "jctype.h"
#include "marks.h"
#include "move.h"

/* Commands:
 *	CapChar
 *	CapWord
 *	CasRegLower
 *	CasRegUpper
 *	LowWord
 *	UppWord
 */

private void
	lower(char *),
	upper(char *),
	setch(char *p, int c);

private void
	CaseReg(jbool up),
	case_reg(LinePtr line1, int char1, LinePtr line2, int char2, jbool up);

void
CapChar(void)
{
	int	num;
	jbool	restore = NO;
	Bufpos	b;

	DOTsave(&b);

	num = arg_value();
	if (num < 0) {
		restore = YES;
		num = -num;
		b_char(num);	/* Cap previous EXP chars */
	}
	while (num--) {
		upper(&linebuf[curchar]);
		if (eolp()) {
			if (curline->l_next == NULL)
				break;

			SetLine(curline->l_next);
		} else
			curchar += 1;
	}
	if (restore)
		SetDot(&b);
}

void
CapWord(void)
{
	int	num,
		restore = NO;
	Bufpos	b;

	DOTsave(&b);
	num = arg_value();
	if (num < 0) {
		restore = YES;
		f_word(num);		/* Cap previous EXP words */
		num = -num;
	}
	while (num--) {
		to_word(FORWARD);	/* Go to the beginning of the next word. */
		if (eobp())
			break;

		upper(&linebuf[curchar]);
		curchar += 1;
		while (!eolp() && jisword(linebuf[curchar])) {
			lower(&linebuf[curchar]);
			curchar += 1;
		}
	}
	if (restore)
		SetDot(&b);
}

private void
case_word(jbool up)
{
	Bufpos	before;

	DOTsave(&before);
	ForWord();	/* this'll go backward if negative argument */
	case_reg(before.p_line, before.p_char, curline, curchar, up);
}

/* Replace *p, which must be in linebuf, with c. */

private void
setch(char *p, int c)
{
	undo_line(curline);	/* before we change it */
	*p = c;
	undo_suspend();
	modify();
	undo_resume();
	makedirty(curline);
}

/* Convert *p (in linebuf) to upper case. */

private void
upper(char *p)
{
	if (jislower(*p))
		setch(p, CharUpcase(*p));
}

/* Convert *p (in linebuf) to lower case. */

private void
lower(char *p)
{
	char c = *p;

	if (jisupper(c))
		setch(p, CharDowncase(c));
}

private void
case_reg(LinePtr line1, int char1, LinePtr line2, int char2, jbool up)
{
	(void) fixorder(&line1, &char1, &line2, &char2);
	DotTo(line1, char1);

	for (;;) {
		if (curline == line2 && curchar == char2)
			break;

		if (!eolp()) {
			if (up)
				upper(&linebuf[curchar]);
			else
				lower(&linebuf[curchar]);
		}
		f_char(1);
	}
}

void
CasRegLower(void)
{
	CaseReg(NO);
}

void
CasRegUpper(void)
{
	CaseReg(YES);
}

private void
CaseReg(jbool up)
{
	Mark	*mp = CurMark();
	Bufpos	savedot;

	DOTsave(&savedot);
	case_reg(curline, curchar, mp->m_line, mp->m_char, up);
	SetDot(&savedot);
}

void
UppWord(void)
{
	case_word(YES);
}

void
LowWord(void)
{
	case_word(NO);
}
