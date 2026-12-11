# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Intervals, not elapsed distance across hidden time, own live coverage."""
from bisect import bisect_left
from .visibility import CallbackCadence, STOP_GAP_US, SUSTAINED_WINDOW_US, output_period


def merged(intervals):
    result = []
    for start, end in sorted(intervals):
        if end <= start:
            continue
        if result and start <= result[-1][1]:
            result[-1] = (result[-1][0], max(end, result[-1][1]))
        else:
            result.append((start, end))
    return result


def complement(start, end, invalid):
    result, at = [], start
    for left, right in merged(invalid):
        if left > at:
            result.append((at, min(left, end)))
        at = max(at, right)
        if at >= end:
            break
    if at < end:
        result.append((at, end))
    return [(left, right) for left, right in result if right > left]


def contains(intervals, start, end=None):
    end = start if end is None else end
    return any(left <= start <= end < right for left, right in intervals)


class PresentationCoverage:
    """Streaming counterpart of visibility.inspect's cadence classifiers.

    Confirmation lags by the cadence window plus its largest valid anchor gap.
    A later low-rate observation can therefore never revoke credited time.
    No application work, decoding, disk scan or repeated full-log sort occurs in
    the collection loop.
    """
    def __init__(self):
        self.start = self.callback = self.feedback = None
        self.clock_ready = False
        self.modes, self.output, self.period = {}, None, None
        self.cadence = CallbackCadence()
        self.invalid = []
        self.presentations = []
        self.presentation_stops = set()
        self.removed = None
        self.unknown = None

    def exclude(self, start, end):
        self.invalid = merged([*self.invalid, (start, end)])

    def observe_presentation(self, at):
        # A late receipt can split an apparent physical gap. Do not store
        # provisional gaps in the permanent callback/output exclusion list.
        index = bisect_left(self.presentations, at)
        before = self.presentations[index - 1] if index else self.start
        after = self.presentations[index] if index < len(self.presentations) else None
        if at == after:
            return
        self.presentation_stops.discard((before, after))
        for left, right in ((before, at), (at, after)):
            if left is not None and right is not None and right - left > STOP_GAP_US:
                self.presentation_stops.add((left, right))
        self.presentations.insert(index, at)

    def observe(self, event):
        kind, at = event['event'], event.get('app_us')
        if kind == 'presentation-clock':
            self.clock_ready = event['compatible']
        elif kind == 'output-mode':
            self.modes[event['output']] = event
        elif kind == 'surface-commit' and self.start is None:
            self.start = at
        elif kind == 'frame-callback':
            previous = self.callback if self.callback is not None else self.start
            if previous is not None and at - previous > STOP_GAP_US:
                self.exclude(previous, at)
            self.callback = at
            low = self.cadence.observe(at, self.period)
            if low:
                self.exclude(low['start_app_us'], low['end_app_us'])
        elif kind == 'presentation-feedback':
            if self.removed is not None:
                self.exclude(self.removed, at)
                self.removed = None
            previous = self.feedback if self.feedback is not None else self.start
            self.observe_presentation(event['presented_app_us'])
            self.feedback = at
            self.output = event['output']
            self.period = output_period(event, self.modes)
            if not self.period:
                if self.unknown is None:
                    self.unknown = previous if previous is not None else self.start
                self.exclude(self.unknown, at)
            elif self.unknown is not None:
                self.exclude(self.unknown, at)
                self.unknown = None
        elif kind == 'output-removed' and event['output'] == self.output:
            self.removed = at

    def intervals(self, start, end, confirmed=False):
        if self.start is None or self.feedback is None or self.callback is None or not self.clock_ready:
            return []
        invalid = [*self.invalid, *self.presentation_stops]
        if self.removed is not None:
            invalid.append((self.removed, end))
        if self.unknown is not None:
            invalid.append((self.unknown, end))
        presentation = self.presentations[-1]
        for at in (self.callback, presentation):
            at = self.start if at is None else at
            if end - at > STOP_GAP_US:
                invalid.append((at, end))
        if confirmed:
            end -= SUSTAINED_WINDOW_US + STOP_GAP_US
        # Both callback and feedback must bracket credited time. In particular,
        # do not credit the tiny callback-to-feedback tail before a later stop
        # classifies that unconfirmed tail as unavailable.
        end = min(end, presentation, self.callback)
        return complement(max(start, self.start), end, invalid) if end > start else []

    def seconds(self, start, end, confirmed=True):
        return sum(right - left for left, right in self.intervals(start, end, confirmed)) / 1000000
