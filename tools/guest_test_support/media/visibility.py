# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Validity of a native surface's callback/presentation observations.

These signals detect suppressed or delayed presentation, not the cause of an
occlusion, and cannot establish that every pixel remained uncovered.
"""
from collections import deque
import statistics


# The ark evidence separates normal 17-50 ms desktop jitter from niri's ~1 s
# hidden callbacks. These classify observation validity, never numeric acceptance.
STOP_GAP_US = 250000
SUSTAINED_WINDOW_US = 2000000
MIN_CALLBACK_RATE_RATIO = .75


class CallbackCadence:
    """A rolling, output-relative rate window shared by analysis and advice."""
    def __init__(self):
        self.period = None
        self.times = deque()

    def observe(self, at, period):
        if period != self.period:
            self.period = period
            self.times.clear()
        if not period:
            return None
        self.times.append(at)
        # Keep one anchor at/before the window boundary. Count actual intervals
        # over their actual duration, not a rounded number of expected callbacks.
        while len(self.times) > 2 and self.times[1] <= at - SUSTAINED_WINDOW_US:
            self.times.popleft()
        elapsed = at - self.times[0]
        if elapsed < SUSTAINED_WINDOW_US:
            return None
        ratio = (len(self.times) - 1) * period / elapsed
        if ratio < MIN_CALLBACK_RATE_RATIO:
            return dict(start_app_us=self.times[0], end_app_us=at,
                        callback_rate_hz=(len(self.times) - 1) * 1e6 / elapsed,
                        output_refresh_hz=1e6 / period, rate_ratio=ratio)
        return None


def output_period(event, modes):
    mode = modes.get(event.get('output'))
    if mode and mode['refresh_millihz'] > 0:
        return event['refresh_ns'] / 1000 if event['refresh_ns'] else 1e9 / mode['refresh_millihz']
    return None


def presentation_gaps(feedback, start):
    """Classify physical gaps in timestamp order, not delivery order."""
    previous = None
    for event in sorted(feedback, key=lambda e: e['presented_app_us']):
        left = previous['presented_app_us'] if previous else start
        right = event['presented_app_us']
        skipped = 0
        if right - left <= STOP_GAP_US and previous and previous['output'] == event['output'] and \
                previous.get('sequence', 0) > 0 and event.get('sequence', 0) > 0:
            skipped = max(0, event['sequence'] - previous['sequence'] - 1)
        yield left, right, skipped
        previous = event


class LiveWarning:
    """Warn during suppressed feedback, even if no further event arrives.

    This is advice, not a visibility assertion or a replacement for inspect().
    Uses the same quarter-second stop and sustained-rate detector as inspect().
    """
    def __init__(self, report=print):
        self.report = report
        self.started = self.callback = self.feedback = None
        self.closed = self.warned = False
        self.modes, self.period = {}, None
        self.cadence = CallbackCadence()
        self.low_rate = False

    def observe(self, event):
        kind = event['event']
        if kind == 'surface-commit' and self.started is None:
            self.started = event['app_us']
        elif kind == 'frame-callback':
            self.callback = event['app_us']
            self.low_rate = self.cadence.observe(self.callback, self.period) is not None
        elif kind == 'presentation-feedback':
            self.feedback = event['app_us']
            self.period = output_period(event, self.modes)
        elif kind == 'output-mode':
            self.modes[event['output']] = event
        elif kind == 'window-end':
            self.closed = True

    def check(self, now_us):
        if self.started is None or self.closed:
            return
        suppressed = self.low_rate or any(now_us - (at if at is not None else self.started) > STOP_GAP_US
                                         for at in (self.callback, self.feedback))
        if suppressed and not self.warned:
            self.report('Window hidden: keep it visible (compositor callbacks/presentation stopped or sustained throttling; interval INVALID).')
        elif self.warned and not suppressed:
            self.report('Window presentation resumed. Earlier hidden intervals remain INVALID.')
        self.warned = suppressed


def inspect(events, observation_end_app_us=None):
    modes = {e['output']: e for e in events if e['event'] == 'output-mode'}
    feedback = [e for e in events if e['event'] == 'presentation-feedback']
    callbacks = [e for e in events if e['event'] == 'frame-callback']
    commits = [e for e in events if e['event'] == 'surface-commit']
    ends = [e for e in events if e['event'] == 'window-end']
    intervals = []

    def invalid(start, end, reason):
        intervals.append(dict(start_app_us=start, end_app_us=max(start, end), reason=reason,
                              status='INVALID'))

    start = commits[0]['app_us'] if commits else (events[0]['app_us'] if events else 0)
    # A killed app cannot emit window-end. Its supervising runner supplies an
    # observation boundary for the unobserved tail, never a presentation time.
    end = ends[-1]['app_us'] if ends else (observation_end_app_us if observation_end_app_us is not None
                                         else (events[-1]['app_us'] if events else start))
    if not events:
        start = end  # No native start was observed; never invent an uptime-long interval.
    if not commits:
        invalid(start, end, 'No native surface commits observed.')
    if not feedback:
        invalid(start, end, 'No compositor presentation feedback observed.')
    if not callbacks:
        invalid(start, end, 'No frame callbacks observed.')
    clocks = [e for e in events if e['event'] == 'presentation-clock']
    if not clocks or not all(e['compatible'] for e in clocks):
        invalid(start, end, 'Presentation clock is unavailable or incompatible.')

    # Track the output selected by feedback, not the first enumerated monitor.
    # A nominal refresh is kept distinct from refresh_ns=0 (VRR/unknown).
    ordered = sorted(events, key=lambda e: e['app_us'])
    current_modes, output, period = {}, None, None
    last_callback = start
    last_feedback = start
    callback_periods = []
    feedback_periods = []
    cadence = CallbackCadence()
    throttling = []
    missed = dict(callback_gap_intervals=0, estimated_callback_refreshes_missed=0,
                  presentation_gap_intervals=0, presentation_refreshes_missed=0,
                  long_callback_gaps=0, long_feedback_gaps=0,
                  scope='Short gaps <=250 ms only; callback missed refreshes are estimates, presentation counts use output sequence gaps.')
    latest_presentation = start
    for left, right, skipped in presentation_gaps(feedback, start):
        latest_presentation = right
        gap = right - left
        feedback_periods.append(gap)
        if gap > STOP_GAP_US:
            missed['long_feedback_gaps'] += 1
            invalid(left, right, 'Presentation feedback stopped for more than 250 ms; visibility/timing unproven.')
        missed['presentation_refreshes_missed'] += skipped
        missed['presentation_gap_intervals'] += int(skipped > 0)
    removed_at = unknown_at = None
    for event in ordered:
        kind, at = event['event'], event['app_us']
        if kind == 'output-mode':
            current_modes[event['output']] = event
        elif kind == 'presentation-feedback':
            output = event['output']
            period = output_period(event, current_modes)
            if not period:
                if unknown_at is None:
                    unknown_at = last_feedback
                invalid(unknown_at, at, 'Synchronized output refresh is unavailable.')
            elif unknown_at is not None:
                invalid(unknown_at, at, 'Synchronized output refresh was unavailable before recovery.')
                unknown_at = None
            if removed_at is not None:
                invalid(removed_at, at, 'Synchronized output was removed before presentation resumed.')
                removed_at = None
            if event['presented_app_us'] < event['submitted_app_us'] - event['mapping_uncertainty_us']:
                invalid(event['submitted_app_us'], at, 'Feedback precedes its surface commit.')
            last_feedback = at
        elif kind == 'frame-callback':
            gap = at - last_callback
            callback_periods.append(gap)
            if gap > STOP_GAP_US:
                missed['long_callback_gaps'] += 1
                invalid(last_callback, at, 'Frame callbacks stopped for more than 250 ms; visibility/timing unproven.')
            elif period:
                skipped = max(0, int(gap / period + .5) - 1)
                missed['estimated_callback_refreshes_missed'] += skipped
                missed['callback_gap_intervals'] += int(skipped > 0)
            low = cadence.observe(at, period)
            if low:
                if throttling and low['start_app_us'] <= throttling[-1]['end_app_us']:
                    throttling[-1]['end_app_us'] = at
                    throttling[-1]['min_rate_ratio'] = min(throttling[-1]['min_rate_ratio'], low['rate_ratio'])
                else:
                    throttling.append(dict(start_app_us=low['start_app_us'], end_app_us=at,
                                           min_rate_ratio=low['rate_ratio']))
            last_callback = at
        elif kind == 'output-removed' and event['output'] == output:
            removed_at = at
    if removed_at is not None:
        invalid(removed_at, end, 'Synchronized output was removed.')
    if unknown_at is not None:
        invalid(unknown_at, end, 'Synchronized output refresh did not resume.')
    if end - last_callback > STOP_GAP_US:
        invalid(last_callback, end, 'Frame callbacks did not resume for more than 250 ms before window close.')
    if end - latest_presentation > STOP_GAP_US:
        invalid(latest_presentation, end, 'Presentation feedback did not resume for more than 250 ms before window close.')
    for window in throttling:
        invalid(window['start_app_us'], window['end_app_us'],
                'Frame callbacks sustained below 75% of output refresh over at least 2 seconds; visibility/timing unproven (throttled).')
    # A discard alone is a measured missing picture, not proof of invisibility.
    # It stays in the feedback summary and actual presentation-rate denominator.
    # Retain individual causes, including overlap; do not silently remove bad
    # intervals or shrink the fixed acceptance duration to manufacture a pass.
    def summary(values):
        return dict(count=len(values), median_us=statistics.median(values) if values else None,
                    max_us=max(values) if values else None)
    selected_outputs = sorted({e['output'] for e in feedback})
    return dict(status='INVALID' if intervals else 'VALID', valid=not intervals,
        invalid_intervals=intervals, observation_app_us=[start, end],
        end_boundary='window-end' if ends else 'observer-end' if observation_end_app_us is not None else 'last-event',
        callback_timing=summary(callback_periods), feedback_timing=summary(feedback_periods),
        missed_frames=missed, sustained_callback_throttling=throttling,
        classification=dict(stop_gap_us=STOP_GAP_US, sustained_window_us=SUSTAINED_WINDOW_US,
                            min_callback_rate_ratio=MIN_CALLBACK_RATE_RATIO),
        outputs=[dict(modes[o], refresh_hz=modes[o]['refresh_millihz'] / 1000)
                 for o in selected_outputs if o in modes],
        presentation_feedback=dict(count=len(feedback), first=feedback[0] if feedback else None,
            last=feedback[-1] if feedback else None,
            refresh_ns=sorted({e['refresh_ns'] for e in feedback}),
            flags=sorted({e['flags'] for e in feedback}),
            pending_at_close=sum(e['event'] == 'feedback-pending' for e in events),
            discarded=sum(e['event'] == 'presentation-discarded' for e in events)),
        limitation='Callbacks and presentation feedback cannot prove absence of partial occlusion. Keep the whole window uncovered.')
