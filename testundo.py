#!/usr/bin/env python3
"""Keystroke tests for undo/redo.  Not needed to build or install Jove.

usage: ./testundo.py [-j jobs] [-r random-sequences] [path-to-jjove]

Runs Jove (default ./jjove) on a pseudo-terminal, types at it, and checks
  - the text, by saving the file and reading it back
  - whether Jove thought the buffer was modified, by whether that final save
    actually wrote the file (the screen is not a reliable guide, because
    redisplay skips characters that are already there)
Needs Python 3.6+ and a Un*x with ptys.  Takes under a minute; most of it is waiting for Jove to go quiet.
"""
import argparse
import fcntl
import multiprocessing
import os
import pty
import random
import select
import signal
import struct
import sys
import tempfile
import termios
import time

QUIET = 0.35        # seconds without output that mean Jove is waiting for us
LBSIZE = 32768      # longest line + 1, see LG_JBUFSIZ in sysdep.h


def cmd(name, *answers):
    """Run a command by name, answering its prompts."""
    return b'\x1bx' + b''.join(a.encode() + b'\r' for a in (name,) + answers)


UNDO = b'\x18u'
REDO = cmd('redo')
SAVE = b'\x18\x13'
EXIT = b'\x18\x03'
FWD, DOWN, BOL, EOL = b'\x06', b'\x0e', b'\x01', b'\x05'
TOP, BOTTOM, MARK = b'\x1b<', b'\x1b>', b'\x00'
DELCH, KILL, YANK, TRANSPOSE = b'\x04', b'\x0b', b'\x19', b'\x14'
UPCASE, DOWNCASE, CAPITALIZE = b'\x1bu', b'\x1bl', b'\x1bc'
DELWHITE, KILLWORD = b'\x1b\\', b'\x1bd'
TRLINES = cmd('transpose-lines')
REPLACE = cmd('replace-string', 'a', 'xy')
INSFILE = cmd('insert-file', 't.txt')
FILL = cmd('fill-paragraph')
UPREGION = cmd('case-region-upper')
TOO_LONG = cmd('character-to-octal-insert') + b'A'  # 4 characters
ALL = [MARK, BOTTOM]

MODIFIED, CLEAN = False, True
ABC = 'abc def\n'
ONE23 = 'one\ntwo\nthree\n'
AAB = 'aa b\nc\na\n'
LONG = 'a' * (LBSIZE - 3) + '\nq\n'

# name, initial text, keys, expected state, expected text (None: don't care)
CASES = [
    ('type, undo', ABC, [b'x', UNDO], CLEAN, ABC),
    ('type, undo, redo', ABC, [b'x', UNDO, REDO], MODIFIED, 'xabc def\n'),
    ('newline, undo', ABC, [FWD, b'\r', UNDO], CLEAN, ABC),
    ('delete char, undo', ABC, [DELCH, UNDO], CLEAN, ABC),
    ('kill, yank, undo x2', ABC, [KILL, YANK, UNDO, UNDO], CLEAN, ABC),

    # the saved position
    ('type, save, type, undo', ABC, [b'x', SAVE, b'y', UNDO], CLEAN, 'xabc def\n'),
    ('undo past save', ABC, [b'x', SAVE, UNDO], MODIFIED, ABC),
    ('undo past save, redo', ABC, [b'x', SAVE, UNDO, REDO], CLEAN, 'xabc def\n'),
    ('more edits than are kept', 'abc\n',
        [b'x\x06\x02' * 50] * 5 + [UNDO * 50] * 4, MODIFIED, 'x' * 50 + 'abc\n'),

    # case changes
    ('upcase word, undo', ABC, [UPCASE, UNDO], CLEAN, ABC),
    ('upcase word, undo, redo', ABC, [UPCASE, UNDO, REDO], MODIFIED, 'ABC def\n'),
    ('upcase, save, undo', ABC, [UPCASE, SAVE, UNDO], MODIFIED, ABC),
    ('upcase, save, undo, redo', ABC, [UPCASE, SAVE, UNDO, REDO], CLEAN, 'ABC def\n'),
    ('upcase, type, undo', ABC, [UPCASE, b'x', UNDO], MODIFIED, 'ABC def\n'),
    ('type, upcase, undo', ABC, [b'x', BOL, UPCASE, UNDO], MODIFIED, 'xabc def\n'),
    ('type, upcase, undo x2', ABC, [b'x', BOL, UPCASE, UNDO, UNDO], CLEAN, ABC),
    ('downcase word, undo', 'ABC def\n', [DOWNCASE, UNDO], CLEAN, 'ABC def\n'),
    ('capitalize 2 words, undo', ABC, [b'\x1b2' + CAPITALIZE, UNDO], CLEAN, ABC),
    ('upcase region', ONE23, ALL + [UPREGION], MODIFIED, ONE23.upper()),
    ('upcase region, undo', ONE23, ALL + [UPREGION, UNDO], CLEAN, ONE23),
    ('upcase region, undo, redo', ONE23, ALL + [UPREGION, UNDO, REDO],
        MODIFIED, ONE23.upper()),

    # other commands that change lines in place, or make several changes
    ('delete-white-space, undo', 'abc   def\n', [FWD * 3, DELWHITE, UNDO],
        CLEAN, 'abc   def\n'),
    ('delete-white-space, undo, redo', 'abc   def\n', [FWD * 3, DELWHITE, UNDO, REDO],
        MODIFIED, 'abcdef\n'),
    ('delete-white-space, type, undo', 'abc   def\n', [FWD * 3, DELWHITE, b'x', UNDO],
        MODIFIED, 'abcdef\n'),
    ('transpose-lines, undo', ONE23, [DOWN, TRLINES, UNDO], CLEAN, ONE23),
    ('transpose-lines, undo, redo', ONE23, [DOWN, TRLINES, UNDO, REDO],
        MODIFIED, 'two\none\nthree\n'),
    ('transpose-lines, type, undo', 'one\ntwo\n', [DOWN, TRLINES, b'x', UNDO],
        MODIFIED, 'two\none\n'),
    ('transpose-characters', ABC, [FWD * 2, TRANSPOSE], MODIFIED, 'acb def\n'),
    ('transpose-characters, undo', ABC, [FWD * 2, TRANSPOSE, UNDO], CLEAN, ABC),
    ('type, transpose-characters, undo', ABC, [b'x', FWD, TRANSPOSE, UNDO],
        MODIFIED, 'xabc def\n'),
    ('transpose-characters, save, type, undo', ABC,
        [FWD * 2, TRANSPOSE, SAVE, b'x', UNDO], CLEAN, 'acb def\n'),
    ('replace', AAB, [REPLACE], MODIFIED, 'xyxy b\nc\nxy\n'),
    ('replace, undo', AAB, [REPLACE, UNDO], CLEAN, AAB),
    ('replace, undo, redo', AAB, [REPLACE, UNDO, REDO], MODIFIED, 'xyxy b\nc\nxy\n'),
    ('type, replace, undo x2', AAB, [b'q', BOL, REPLACE, UNDO, UNDO], CLEAN, AAB),
    ('query-replace 1 of 2, undo', 'a\na\n',
        [cmd('query-replace-string', 'a', 'xy'), b'y', b'q', UNDO], CLEAN, 'a\na\n'),
    ('insert-file, undo, redo', 'one\ntwo\n', [INSFILE, UNDO, REDO],
        MODIFIED, 'one\ntwo\n' * 2),
    ('type below, insert-file, undo x2', 'one\ntwo\n',
        [DOWN, b'q', TOP, INSFILE, UNDO, UNDO], CLEAN, 'one\ntwo\n'),
    ('fill-paragraph, undo', 'aaa bbb ccc\nddd   eee\nfff\n', [FILL, UNDO],
        CLEAN, 'aaa bbb ccc\nddd   eee\nfff\n'),

    # a command that fails half way must not stop later ones being recorded
    ('failed insert, type below, undo', LONG, [EOL, TOO_LONG, DOWN + BOL, b'z', UNDO],
        MODIFIED, lambda text: text.endswith('\nq\n')),
]

RANDOM_TEXT = ('The quick  brown fox\njumps   over\n\n\tthe lazy dog\n'
               'hello there Bell\nlast line\n')
RANDOM_MOVES = [FWD * 3, DOWN, b'\x10', BOL, EOL, b'\x1bf', TOP, BOTTOM]
RANDOM_EDITS = [
    b'hello ', b'Zq', b'\r', DELCH, KILL, YANK, TRANSPOSE, UPCASE, DOWNCASE,
    CAPITALIZE, DELWHITE, KILLWORD, TRLINES, FILL, INSFILE,
    cmd('replace-string', 'e', 'EE'), cmd('replace-string', 'l', ''),
    MARK + DOWN * 2 + UPREGION, MARK + DOWN + FWD + cmd('kill-region'),
]
RANDOM_LEN = 14


def drain(fd, quiet):
    while select.select([fd], [], [], quiet)[0]:
        try:
            if not os.read(fd, 65536):
                return
        except OSError:     # Linux reports EOF on a pty this way
            return


def run(jove, text, keys):
    """Type keys at Jove editing text; return (was it unmodified, text)."""
    with tempfile.TemporaryDirectory(prefix='testundo') as d:
        fname = os.path.join(d, 't.txt')
        with open(fname, 'w') as f:
            f.write(text)
        pid, fd = pty.fork()
        if pid == 0:
            try:
                os.chdir(d)
                os.environ.update(HOME=d, TERM='vt100')
                os.execv(jove, [jove, '-J', 't.txt'])   # -J: no system jove.rc
            finally:
                os._exit(127)
        try:
            fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 80, 0, 0))
            drain(fd, 1.0)
            for k in keys:
                os.write(fd, k)
                drain(fd, QUIET)
            before = os.stat(fname).st_mtime_ns
            os.write(fd, SAVE)
            drain(fd, 2 * QUIET)
            clean = os.stat(fname).st_mtime_ns == before
            with open(fname) as f:
                result = f.read()
            os.write(fd, EXIT)
            drain(fd, QUIET)
        finally:
            for _ in range(20):
                if os.waitpid(pid, os.WNOHANG)[0]:
                    break
                time.sleep(0.1)
            else:
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
            os.close(fd)
        return clean, result


def state(clean):
    return 'unmodified' if clean else 'modified'


def check_case(jove, n):
    name, text, keys, want_clean, want = CASES[n]
    clean, got = run(jove, text, keys)
    why = []
    if clean != want_clean:
        why.append('buffer %s, expected %s' % (state(clean), state(want_clean)))
    if not (want is None or (want(got) if callable(want) else got == want)):
        why.append('text %r' % got[-80:])
    return name, why


def check_random(jove, seed):
    """Undoing everything gives the original; redoing it all gives the edits."""
    rnd = random.Random(seed)
    keys = [k for _ in range(RANDOM_LEN)
            for k in (rnd.choice(RANDOM_MOVES), rnd.choice(RANDOM_EDITS))]
    undo = [UNDO] * (RANDOM_LEN + 2)    # the extra ones should do nothing
    redo = [REDO] * (RANDOM_LEN + 2)
    why = []
    edited = run(jove, RANDOM_TEXT, keys)[1]
    clean, undone = run(jove, RANDOM_TEXT, keys + undo)
    redone = run(jove, RANDOM_TEXT, keys + undo + redo)[1]
    if edited == RANDOM_TEXT:
        why.append('the edits did nothing')
    if undone != RANDOM_TEXT:
        why.append('undo gave %r' % undone)
    if not clean:
        why.append('buffer modified after undoing everything')
    if redone != edited:
        why.append('redo gave %r, expected %r' % (redone, edited))
    return 'random sequence %d' % seed, why


def check(job):
    func, jove, n = job
    try:
        return func(jove, n)
    except Exception as e:
        return '%s %d' % (func.__name__, n), ['%s: %s' % (type(e).__name__, e)]


def main():
    ap = argparse.ArgumentParser(description='Keystroke tests for undo/redo.')
    ap.add_argument('jove', nargs='?', default='./jjove')
    ap.add_argument('-j', '--jobs', type=int, default=20)
    ap.add_argument('-r', '--random', type=int, default=8, metavar='N',
                    help='number of random sequences (default 8)')
    args = ap.parse_args()
    jove = os.path.abspath(args.jove)
    if not os.access(jove, os.X_OK):
        ap.error('cannot run %s (build it first?)' % jove)

    jobs = [(check_random, jove, n) for n in range(args.random)]
    jobs += [(check_case, jove, n) for n in range(len(CASES))]
    failed = 0
    with multiprocessing.Pool(args.jobs) as pool:
        for name, why in pool.imap(check, jobs):
            print('%-4s %s%s' % ('FAIL' if why else 'ok', name,
                                 ': ' + '; '.join(why) if why else ''), flush=True)
            failed += bool(why)
    print('%d of %d passed' % (len(jobs) - failed, len(jobs)))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
