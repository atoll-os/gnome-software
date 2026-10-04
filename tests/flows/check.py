#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Jake White
#
# Checks the UI trace of one flow against the invariants every flow must
# keep and the expectations in the [expect] section of the flow file. See
# README.md for the rules. Standard library only.
#
# Prints one word, PASS, FAIL, XFAIL (failed as expected) or XPASS (passed
# although marked as expected to fail), writes the details to --report, and
# exits 0 for PASS and XFAIL, 1 otherwise.

import argparse
import json
import os
import re
import sys

# A Cancel button left on screen without a job for this long counts; the
# page learns about a finished job from an idle callback, a frame later.
CANCEL_GRACE_MS = 100

TIME_SCALE = float(os.environ.get('FLOW_TIME_SCALE', '1'))

# I5: the longest a frame may take, from the previous one, once the script
# runs. Unset or empty, the longest frame is only reported.
FRAME_BUDGET_MS = os.environ.get('FLOW_FRAME_BUDGET_MS') or None

# I6: the longest a row may stay on screen sliding shut, or shut, before
# it is gone; the animation takes a quarter of a second
UNREVEAL_LIMIT_MS = 1000

# The member of a page and its value while the page shows its list
LIST_SHOWN = {
    'installed': ('stack', 'view'),
    'updates': ('stack', 'view'),
    'search': ('stack', 'results'),
    'extras': ('stack', 'results'),
    'overview': ('stack', 'ready'),
    'category': ('state', 'ready'),
}

OPS = {
    '==': lambda a, b: a == b,
    '<=': lambda a, b: a <= b,
    '>=': lambda a, b: a >= b,
    '<': lambda a, b: a < b,
    '>': lambda a, b: a > b,
}


def load_trace(path):
    lines = []
    try:
        with open(path) as f:
            for n, line in enumerate(f, 1):
                line = line.strip()
                if not line:
                    continue
                try:
                    lines.append(json.loads(line))
                except ValueError:
                    lines.append({'k': 'broken', 't': 0, 'line': n})
    except OSError:
        pass
    return lines


def load_expectations(path):
    rules = []
    section = None
    with open(path) as f:
        for n, line in enumerate(f, 1):
            line = line.strip()
            if line.startswith('['):
                section = line
                continue
            if section != '[expect]' or not line or line.startswith('#'):
                continue
            rules.append((n, line))
    return rules


def lookup(obj, path):
    """The member at a dotted path; a number is an index into a list."""
    for part in path.split('.'):
        if isinstance(obj, list) and part.isdigit():
            if int(part) >= len(obj):
                return None
            obj = obj[int(part)]
            continue
        if not isinstance(obj, dict) or part not in obj:
            return None
        obj = obj[part]
    return obj


def token(value):
    """The value at a path as one word of a sequence."""
    if value is None:
        return '-'
    if isinstance(value, list):
        words = [str(v).replace('(off)', ':off') for v in value]
        return ','.join(words) if words else '(none)'
    if isinstance(value, bool):
        return 'true' if value else 'false'
    return str(value).replace('(off)', ':off')


def predicate(frame, pred):
    """<path>=<value>, <path>!=<value> or <path>~<text>, or several of them
    joined with & which must all hold."""
    if '&' in pred:
        return all(predicate(frame, p) for p in pred.split('&'))
    m = re.match(r'^([\w.-]+)(!=|=|~)(.*)$', pred)
    if not m:
        raise ValueError('bad predicate ' + pred)
    path, op, expected = m.groups()
    value = lookup(frame, path)
    if value is None:
        return False
    if isinstance(value, list):
        text = ','.join(str(v) for v in value)
    elif isinstance(value, bool):
        text = 'true' if value else 'false'
    else:
        text = str(value)
    if op == '=':
        return text == expected
    if op == '!=':
        return text != expected
    return expected in text


class Checker:
    def __init__(self, trace, rc, stderr):
        self.trace = trace
        self.rc = rc
        self.stderr = stderr
        self.frames = [e for e in trace if e.get('k') == 'frame']
        self.failures = []
        self.notes = []

    def fail(self, msg):
        self.failures.append(msg)

    def segment(self, mark, kind='frame'):
        return [e for e in self.trace
                if e.get('k') == kind and (mark is None or e.get('mark') == mark)]

    def segment_with_start(self, mark):
        """The frames of the segment, preceded by the frame that was on
        screen when the segment began."""
        frames = self.segment(mark)
        if mark is None:
            return frames
        first = next((i for i, e in enumerate(self.trace) if e.get('mark') == mark), None)
        if first is None:
            return frames
        before = [e for e in self.trace[:first] if e.get('k') == 'frame']
        return before[-1:] + frames

    def timeline(self, mark):
        """The state over time: every frame, and every change of the job
        counts, as the last frame plus 'jobs' and 'ops'."""
        state = {}
        counts = {'jobs': 0, 'ops': 0}
        out = []
        for e in self.trace:
            if e.get('k') == 'frame':
                state = e
            elif e.get('k') == 'event' and 'ops' in e:
                counts = {'jobs': e['jobs'], 'ops': e['ops']}
            else:
                continue
            if mark is not None and e.get('mark') != mark:
                continue
            view = dict(state)
            view.update(counts)
            view['t'] = e['t']
            view['mark'] = e['mark']
            out.append(view)
        return out

    # Invariants every flow keeps

    def check_run(self):
        steps = [e for e in self.trace if e.get('k') == 'step']
        for s in steps:
            if s.get('result') == 'fail':
                self.fail('step %d (line %d) "%s %s" failed: %s'
                          % (s['i'], s['line'], s['cmd'], s.get('arg') or '',
                             s.get('message', '')))
        if not any(e.get('k') == 'end' for e in self.trace):
            self.fail('the trace has no end: the app died, hung or never '
                      'started the script (exit status %s)' % self.rc)
        elif self.rc != 0:
            self.fail('the app exited with status %s after the script' % self.rc)
        if any(e.get('k') == 'broken' for e in self.trace):
            self.fail('the trace has broken lines')

    def check_cancel_has_job(self):
        """I1: no Cancel button unless a real job is pending."""
        start = None
        for i, f in enumerate(self.frames):
            d = f.get('details')
            bad = (d is not None and d.get('stack') == 'ready'
                   and any(b.startswith('cancel') for b in d.get('buttons', []))
                   and not d.get('pending')
                   and (d.get('app') or {}).get('state') not in
                   ('installing', 'removing', 'downloading', 'queued'))
            if bad and start is None:
                start = f
            if not bad and start is not None:
                if f['t'] - start['t'] > CANCEL_GRACE_MS * TIME_SCALE:
                    self.fail('I1: Cancel without a job for %.0f ms from %.0f ms (mark %s), app %s'
                              % (f['t'] - start['t'], start['t'], start['mark'],
                                 (start['details'].get('app') or {}).get('state')))
                start = None
        if start is not None:
            self.fail('I1: Cancel without a job from %.0f ms (mark %s) to the end'
                      % (start['t'], start['mark']))

    def check_button_area(self):
        """I2: the ready details page always shows a button or progress."""
        for f in self.frames:
            d = f.get('details')
            if d is None or d.get('stack') != 'ready':
                continue
            progress = d.get('progress') or {}
            if d.get('buttons') or progress.get('status') or progress.get('percent'):
                continue
            self.fail('I2: empty button area at %.0f ms (mark %s), app state %s'
                      % (f['t'], f['mark'], (d.get('app') or {}).get('state')))

    def check_frame_budget(self):
        """I5: no frame comes long after the previous one."""
        started = next((e['t'] for e in self.trace if e.get('k') == 'step'), None)
        gaps = [e for e in self.trace if e.get('k') == 'gap'
                and started is not None and e['t'] >= started]
        if not gaps:
            self.notes.append('I5: no frame took longer than the trace records (50 ms)')
            return
        worst = max(gaps, key=lambda e: e['ms'])
        self.notes.append('I5: %d frames over 50 ms, the longest %d ms at %.0f ms (mark %s)'
                          % (len(gaps), worst['ms'], worst['t'], worst['mark']))
        if FRAME_BUDGET_MS is None:
            return
        budget = float(FRAME_BUDGET_MS) * TIME_SCALE
        for e in gaps:
            if e['ms'] > budget:
                self.fail('I5: a frame took %d ms at %.0f ms (mark %s), over the budget of %.0f ms'
                          % (e['ms'], e['t'], e['mark'], budget))

    def check_rows(self):
        """I6: a list shows a key at most once within a section, and at
        most once across a page except for rows sliding shut, which are
        gone, or hidden, within UNREVEAL_LIMIT_MS."""
        limit = UNREVEAL_LIMIT_MS * TIME_SCALE
        sliding = {}   # row pointer -> (since, key, page)
        last_t = 0
        failed = set()

        def fail_once(what, message):
            if what not in failed:
                failed.add(what)
                self.fail(message)

        for f in self.trace:
            last_t = max(last_t, f.get('t', 0))
            if f.get('k') != 'frame':
                continue
            seen_rows = set()
            for name, page in f.items():
                if not isinstance(page, dict):
                    continue
                sections = page.get('sections', [])
                if isinstance(sections, dict):
                    sections = list(sections.values())
                groups = [s.get('rows', []) for s in sections if isinstance(s, dict)]
                if isinstance(page.get('rows'), list):
                    groups.append(page['rows'])
                live = {}
                for gi, rows in enumerate(groups):
                    in_group = {}
                    for row in rows:
                        if not isinstance(row, dict) or 'unrevealing' not in row:
                            continue
                        key = row.get('key')
                        seen_rows.add(row['row'])
                        if key is not None:
                            if key in in_group:
                                fail_once(('dup', name, key),
                                          'I6: at %.0f ms (mark %s) %s shows %s twice in one list'
                                          % (f['t'], f['mark'], name, key))
                            in_group[key] = row
                        if row['unrevealing'] and row.get('visible'):
                            sliding.setdefault(row['row'], (f['t'], key, name))
                        else:
                            sliding.pop(row['row'], None)
                        if not row['unrevealing'] and row.get('visible') and key is not None:
                            if key in live:
                                fail_once(('live', name, key),
                                          'I6: at %.0f ms (mark %s) %s shows %s in two rows'
                                          % (f['t'], f['mark'], name, key))
                            live[key] = row
            for ptr in [p for p in sliding if p not in seen_rows]:
                del sliding[ptr]
            for ptr, (since, key, name) in sliding.items():
                if f['t'] - since > limit:
                    fail_once(('stuck', ptr),
                              'I6: at %.0f ms (mark %s) the row of %s on %s is still shown %.0f ms after it began to slide shut'
                              % (f['t'], f['mark'], key, name, f['t'] - since))
        for ptr, (since, key, name) in sliding.items():
            if last_t - since > limit:
                fail_once(('stuck', ptr),
                          'I6: the row of %s on %s is still shown at the end, %.0f ms after it began to slide shut'
                          % (key, name, last_t - since))

    def check_objects(self):
        """I3: at each checkpoint, every object shown for an app id is in
        the same state."""
        mode = None
        for e in self.trace:
            if e.get('k') == 'frame':
                mode = e.get('mode')
            if e.get('k') != 'checkpoint':
                continue
            cp = e
            states = {}
            def add(app, where):
                if not app or not app.get('id'):
                    return
                states.setdefault(app['id'], set()).add((app['state'], app['ptr'], where))
            check = (cp.get('check') or '').split() or [mode, 'details']
            pages = {name: page for name, page in cp.get('pages', {}).items() if name in check}
            add((pages.get('details') or {}).get('app'), 'details')
            for name, page in pages.items():
                for row in page.get('rows', []):
                    add(row.get('app'), name)
                sections = page.get('sections', {})
                if isinstance(sections, dict):
                    sections = sections.values()
                for section in sections:
                    for row in section.get('rows', []):
                        add(row.get('app'), name)
            for app_id, seen in states.items():
                if len({s for s, _, _ in seen}) > 1:
                    self.fail('I3: at %.0f ms (mark %s) %s is shown in different states: %s'
                              % (cp['t'], cp['mark'], app_id,
                                 ', '.join('%s %s on %s' % s for s in sorted(seen))))

    # Rules of the [expect] section

    @staticmethod
    def split_mark(args):
        mark = None
        rest = []
        for a in args:
            if a.startswith('@') and mark is None:
                mark = a[1:]
            else:
                rest.append(a)
        return mark, rest

    def rule_sequence(self, args):
        mark, rest = self.split_mark(args)
        path, regex = rest[0], ' '.join(rest[1:])
        words = []
        frames = self.segment_with_start(mark)
        # a sequence of the details page is about the app shown last
        app_id = None
        for f in frames:
            if lookup(f, 'details.stack') == 'ready':
                app_id = lookup(f, 'details.app.id')
        for f in frames:
            if path.startswith('details.') and (lookup(f, 'details.stack') != 'ready' or
                                                lookup(f, 'details.app.id') != app_id):
                continue
            value = lookup(f, path)
            if value is None:
                continue
            w = token(value)
            if not words or words[-1] != w:
                words.append(w)
        seq = ' '.join(words)
        if not re.fullmatch(regex, seq):
            self.fail('sequence of %s%s is "%s", expected /%s/'
                      % (path, ' @' + mark if mark else '', seq, regex))

    def rule_rising(self, args):
        """rising <path> [@mark]: the percentages the path shows over the
        segment never go down, whatever it shows between them."""
        mark, rest = self.split_mark(args)
        path = rest[0]
        last = None
        for f in self.segment(mark):
            value = lookup(f, path)
            if not isinstance(value, str) or not re.fullmatch(r'[0-9]+%', value):
                continue
            percent = int(value[:-1])
            if last is not None and percent < last:
                self.fail('rising %s: %d%% after %d%% at %.0f ms (mark %s)'
                          % (path, percent, last, f['t'], f['mark']))
                return
            last = percent

    def rule_never(self, args):
        mark, rest = self.split_mark(args)
        pred = rest[0]
        for f in self.timeline(mark):
            if predicate(f, pred):
                self.fail('never %s: holds at %.0f ms (mark %s)' % (pred, f['t'], f['mark']))
                return

    def rule_eventually(self, args):
        mark, rest = self.split_mark(args)
        pred = rest[0]
        if not any(predicate(f, pred) for f in self.timeline(mark)):
            self.fail('eventually %s: never holds%s' % (pred, ' @' + mark if mark else ''))

    def rule_count(self, args):
        mark, rest = self.split_mark(args)
        what, op, n = rest[0], rest[1], int(rest[2])
        event, _, detail = what.partition(':')
        count = 0
        for e in self.segment(mark, 'event'):
            if e.get('e') != event:
                continue
            if detail and detail not in (e.get('detail'), e.get('job')) and \
               not any(a.get('id') == detail for a in e.get('apps', [])):
                continue
            count += 1
        if not OPS[op](count, n):
            self.fail('count %s%s is %d, expected %s %d'
                      % (what, ' @' + mark if mark else '', count, op, n))

    def rule_spinner_phases(self, args):
        """Times the page's stack went to the spinner while it was shown."""
        mark, rest = self.split_mark(args)
        page, op, n = rest[0], rest[1], int(rest[2])
        phases = 0
        last = None
        for f in self.segment(mark):
            stack = lookup(f, page + '.stack')
            if stack is None:
                last = None
                continue
            if stack == 'spinner' and last != 'spinner':
                phases += 1
            last = stack
        if not OPS[op](phases, n):
            self.fail('spinner-phases %s%s is %d, expected %s %d'
                      % (page, ' @' + mark if mark else '', phases, op, n))

    def page_rows(self, frame, page):
        p = frame.get(page) or {}
        sections = p.get('sections', {})
        if isinstance(sections, dict):
            sections = sections.values()
        rows = []
        for section in sections:
            rows.extend(section.get('rows', []))
        rows.extend(p.get('rows', []))
        return rows

    def rule_rows_kept(self, args):
        """Once the page shows its list, it keeps showing it: no spinner, no
        empty list, and no row of an app replaced by a new one."""
        mark, rest = self.split_mark(args)
        page = rest[0]
        member, view = LIST_SHOWN.get(page, ('stack', 'view'))
        shown = {}
        in_view = False
        for f in self.segment_with_start(mark):
            p = f.get(page)
            if p is None:
                continue
            rows = self.page_rows(f, page)
            if not in_view:
                if p.get(member) != view or not rows:
                    continue
                in_view = True
            if p.get(member) != view:
                self.fail('rows-kept %s: the list was replaced by "%s" at %.0f ms (mark %s)'
                          % (page, p.get(member), f['t'], f['mark']))
                return
            if not rows:
                self.fail('rows-kept %s: the list was empty at %.0f ms (mark %s)'
                          % (page, f['t'], f['mark']))
                return
            # a page with sections may show an app in more than one
            for row in rows:
                app_id = (row.get('app') or {}).get('id')
                old = shown.setdefault((row.get('section'), app_id), row['row'])
                if old != row['row']:
                    self.fail('rows-kept %s: the row of %s was rebuilt at %.0f ms (mark %s)'
                              % (page, app_id, f['t'], f['mark']))
                    return
        if not in_view:
            self.fail('rows-kept %s: the page never showed its list%s'
                      % (page, ' @' + mark if mark else ''))

    def rule_time(self, args):
        """time <pred> [@mark] < <ms>: the first frame of the segment in
        which the predicate holds comes within the bound, measured from the
        start of the segment."""
        mark, rest = self.split_mark(args)
        pred, op, ms = rest[0], rest[1], float(rest[2]) * TIME_SCALE
        steps = [e for e in self.trace if e.get('k') == 'step' and e.get('cmd') == 'mark'
                 and e.get('arg') == mark and e.get('result') == 'ok']
        start = steps[0]['t'] if steps else 0
        for f in self.timeline(mark):
            if predicate(f, pred):
                if not OPS[op](f['t'] - start, ms):
                    self.fail('time %s%s is %.0f ms, expected %s %.0f'
                              % (pred, ' @' + mark if mark else '', f['t'] - start, op, ms))
                return
        self.fail('time %s: never holds%s' % (pred, ' @' + mark if mark else ''))

    def run(self, rules):
        xfail = None
        self.check_run()
        self.check_cancel_has_job()
        self.check_button_area()
        self.check_objects()
        self.check_rows()
        self.check_frame_budget()
        for n, line in rules:
            words = line.split()
            name, args = words[0], words[1:]
            if name == 'xfail':
                xfail = ' '.join(args)
                continue
            fn = getattr(self, 'rule_' + name.replace('-', '_'), None)
            if fn is None:
                self.fail('line %d: unknown rule %s' % (n, name))
                continue
            try:
                fn(args)
            except (IndexError, ValueError, re.error) as e:
                self.fail('line %d: bad rule "%s": %s' % (n, line, e))
        return xfail


PROBLEM = re.compile(r'WARNING|CRITICAL|ERROR|Bail out!')


def is_problem(line):
    return PROBLEM.search(line) is not None


def load_ignore(path):
    if not path or not os.path.exists(path):
        return []
    with open(path) as f:
        return [re.compile(l.rstrip('\n')) for l in f if l.strip() and not l.startswith('#')]


def ignored(line, rules):
    return any(r.search(line) for r in rules)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--flow', required=True)
    parser.add_argument('--trace', required=True)
    parser.add_argument('--stderr')
    parser.add_argument('--rc', type=int, default=0)
    parser.add_argument('--replay', help='the output of flow-replay for the trace')
    parser.add_argument('--ignore', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'stderr.ignore'),
                        help='regexes of stderr lines I4 accepts (default: stderr.ignore next to this file)')
    parser.add_argument('--report')
    args = parser.parse_args()

    stderr = []
    if args.stderr and os.path.exists(args.stderr):
        with open(args.stderr, errors='replace') as f:
            stderr = [l.rstrip('\n') for l in f if l.strip()]

    checker = Checker(load_trace(args.trace), args.rc, stderr)
    xfail = checker.run(load_expectations(args.flow))

    # the store's message log replays with the records' invariants holding
    if args.replay:
        with open(args.replay, errors='replace') as f:
            replay = [l.strip() for l in f if l.startswith('replay:')]
        failures = [l for l in replay if 'FAIL' in l or 'failures' in l]
        if failures:
            checker.fail(failures[0])
        elif not any(l.startswith('replay: OK') for l in replay):
            checker.fail('replay: no result')

    # I4: no warning, critical or error on stderr, other than the ones the
    # ignore file lists as noise of the test environment
    unexpected = [l for l in stderr if is_problem(l) and not ignored(l, load_ignore(args.ignore))]
    if unexpected:
        checker.fail('I4: %d warnings, criticals or errors on stderr, first: %s'
                     % (len(unexpected), unexpected[0]))

    if checker.failures:
        result = 'XFAIL' if xfail else 'FAIL'
    else:
        result = 'XPASS' if xfail else 'PASS'

    report = [result]
    if xfail:
        report.append('expected to fail: ' + xfail)
    report += checker.failures
    report += checker.notes
    if args.report:
        with open(args.report, 'w') as f:
            f.write('\n'.join(report) + '\n')
    print(result)
    return 0 if result in ('PASS', 'XFAIL') else 1


if __name__ == '__main__':
    sys.exit(main())
