# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Validity of a native surface's callback/presentation observations.

These signals detect suppressed or delayed presentation, not the cause of an
occlusion, and cannot establish that every pixel remained uncovered.
"""
import statistics


class LiveWarning:
    """Warn during suppressed feedback, even if no further event arrives.

    This is advice, not a visibility assertion or a replacement for inspect().
    A quarter-second debounce avoids terminal spam from ordinary dispatch jitter;
    the stricter validity intervals below are unchanged.
    """
    def __init__(self, report=print):
        self.report = report
        self.started = self.callback = self.feedback = None
        self.closed = self.warned = False

    def observe(self, event):
        kind = event['event']
        if kind == 'surface-commit' and self.started is None:
            self.started = event['app_us']
        elif kind == 'frame-callback':
            self.callback = event['app_us']
        elif kind == 'presentation-feedback':
            self.feedback = event['app_us']
        elif kind == 'window-end':
            self.closed = True

    def check(self, now_us):
        if self.started is None or self.closed:
            return
        suppressed = any(now_us - (at if at is not None else self.started) > 250000
                         for at in (self.callback, self.feedback))
        if suppressed and not self.warned:
            self.report('Window hidden: keep it visible (compositor callbacks/presentation stopped; interval INVALID).')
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

    def callback_limit(period):
        # Allow dispatch jitter without hiding half-rate callbacks on 120/144 Hz
        # outputs. This is validity classification, not a relaxed frame-rate gate.
        return max(period * 1.5, period + 2000)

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
    for event in ordered:
        kind, at = event['event'], event['app_us']
        if kind == 'output-mode':
            current_modes[event['output']] = event
        elif kind == 'presentation-feedback':
            output = event['output']
            mode = current_modes.get(output)
            if not mode or mode['refresh_millihz'] <= 0:
                invalid(event['submitted_app_us'], at, 'Synchronized output refresh is unavailable.')
            else:
                period = event['refresh_ns'] / 1000 if event['refresh_ns'] else 1e9 / mode['refresh_millihz']
            if event['presented_app_us'] < event['submitted_app_us'] - event['mapping_uncertainty_us']:
                invalid(event['submitted_app_us'], at, 'Feedback precedes its surface commit.')
            feedback_periods.append(at - last_feedback)
            # Delayed feedback is not substituted with its receive timestamp.
            if period and at - last_feedback > max(period * 3, period + 20000):
                invalid(last_feedback, at, 'Presentation feedback stopped or was delayed; visibility/timing unproven.')
            last_feedback = at
        elif kind == 'frame-callback':
            gap = at - last_callback
            callback_periods.append(gap)
            if period and gap > callback_limit(period):
                invalid(last_callback, at, 'Frame callbacks stopped or were throttled; visibility/timing unproven.')
            last_callback = at
        elif kind == 'output-removed' and event['output'] == output:
            invalid(at, end, 'Synchronized output was removed.')
    if period:
        if end - last_callback > callback_limit(period):
            invalid(last_callback, end, 'Frame callbacks did not resume before window close.')
        if end - last_feedback > max(period * 3, period + 20000):
            invalid(last_feedback, end, 'Presentation feedback did not resume before window close.')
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
        outputs=[dict(modes[o], refresh_hz=modes[o]['refresh_millihz'] / 1000)
                 for o in selected_outputs if o in modes],
        presentation_feedback=dict(count=len(feedback), first=feedback[0] if feedback else None,
            last=feedback[-1] if feedback else None,
            refresh_ns=sorted({e['refresh_ns'] for e in feedback}),
            flags=sorted({e['flags'] for e in feedback}),
            pending_at_close=sum(e['event'] == 'feedback-pending' for e in events),
            discarded=sum(e['event'] == 'presentation-discarded' for e in events)),
        limitation='Callbacks and presentation feedback cannot prove absence of partial occlusion. Keep the whole window uncovered.')
