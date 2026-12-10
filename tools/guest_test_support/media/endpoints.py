# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Retain every probe and both native endpoints; invalid is not missing data."""
import json
from .coverage import contains


def trace(events, click, expected, end=float('inf')):
    """Join the alternating pixel response to the accepted pointer-down and its actual presentation."""
    start = click['capture_us']
    receipt = next((row for row in events if row['event'] == 'interaction' and
                    row.get('kind') == 'pointer' and row['id'] == click['id']), None)
    frames, commits = {}, {}
    if receipt and receipt['outcome'] == 'accepted' and click['id'] and receipt['dispatch_us'] and \
            receipt['capture_us'] == start:
        # Dispatch and frame capture share the guest clock; queue, picture
        # ready, submission and presentation share the app clock.
        for row in events:
            if row['event'] == 'frame' and row.get('response') == expected and \
                    (row['document'], row['generation']) == (receipt['document'], receipt['generation']) and \
                    row['capture_us'] >= receipt['dispatch_us']:
                frames[row['sequence']] = row
        for index, row in enumerate(events):
            frame = frames.get(row.get('picture_sequence'))
            if row['event'] == 'surface-commit' and frame and \
                    (row['document'], row['generation']) == (frame['document'], frame['generation']) and \
                    start <= row['ready_app_us'] <= row['submitted_app_us'] <= row['app_us'] < end:
                commits[row['commit']] = (index, row)
    committed = next((row for _, row in commits.values() if row['source_update']), None)
    presented = presented_commit = None
    for index, row in enumerate(events):
        if row['event'] != 'presentation-feedback' or row['commit'] not in commits:
            continue
        commit_index, commit = commits[row['commit']]
        if commit_index < index and row['picture_sequence'] == commit['picture_sequence'] and \
                row['submitted_app_us'] == commit['submitted_app_us'] and \
                commit['submitted_app_us'] <= row['presented_app_us'] <= row['app_us'] < end:
            presented, presented_commit = row, commit
            break
    return receipt, frames, committed, presented, presented_commit


class Probe:
    """Allow only one outstanding toggle, until matching feedback has arrived."""
    def __init__(self, client, index):
        self.after = len(client.events)
        self.click = client.command(client.fixture_click_command(104, 48), 'click-queued')
        self.expected = index % 2 == 1

    def complete(self, events):
        return trace(events[self.after:], self.click, self.expected)[3] is not None


def export(events, root, valid_intervals, *, observation_end_app_us=None):
    clicks = [i for i, row in enumerate(events) if row['event'] == 'click-queued'][1:]
    probes = []
    for i, index in enumerate(clicks):
        click = events[index]
        start = click['capture_us']
        stop = clicks[i + 1] if i + 1 < len(clicks) else len(events)
        end = events[stop]['capture_us'] if stop < len(events) else float('inf')
        observation_end = min(end, observation_end_app_us) if observation_end_app_us is not None else end
        # A fast receipt may reach stdout before click-queued. IDs and clocks,
        # not the order of independent stdout writers, join those events.
        begin = clicks[i - 1] + 1 if i else 0
        receipt, frames, committed, presented, presented_commit = trace(
            events[begin:stop], click, i % 2 == 0, end)
        probe = dict(probe=i + 1, click=click, pointer_down_receipt=receipt,
            source_transition=min(frames.values(), key=lambda row: row['sequence'], default=None),
            first_response_commit=committed,
            first_response_frame=frames.get(committed.get('picture_sequence')) if committed else None,
            first_physical_response=presented, commit_of_first_physical_response=presented_commit,
            first_presented_frame=frames.get(presented.get('picture_sequence')) if presented else None,
            input_to_commit_us=committed['submitted_app_us'] - start if committed else None,
            input_to_presented_picture_commit_us=presented_commit['submitted_app_us'] - start if presented_commit else None,
            input_to_physical_presentation_us=presented['presented_app_us'] - start if presented else None,
            ordered=presented is not None,
            started_valid=contains(valid_intervals, start),
            observation_valid=start < observation_end < float('inf') and
                contains(valid_intervals, start, observation_end - 1),
            missing_commit=committed is None, missing_presentation=presented is None,
            commit_valid=bool(committed and contains(valid_intervals, start, committed['submitted_app_us'])),
            presentation_valid=bool(presented and contains(valid_intervals, start, presented['presented_app_us'])))
        probes.append(probe)

    def summary(key, validity=None):
        values = sorted(row[key] for row in probes if row[key] is not None and (not validity or row[validity]))
        return dict(samples=len(values), p95_us=values[min(len(values)-1, int(len(values)*.95))] if values else None,
                    max_us=max(values) if values else None, values=values)
    result = dict(probes=len(probes), missing_commit=sum(row['missing_commit'] for row in probes),
        missing_presentation=sum(row['missing_presentation'] for row in probes),
        ordered_probes=sum(row['ordered'] for row in probes),
        valid_order_failed=sum(row['observation_valid'] and not row['ordered'] for row in probes),
        raw_commit=summary('input_to_commit_us'), raw_presentation=summary('input_to_physical_presentation_us'),
        valid_commit=summary('input_to_commit_us', 'commit_valid'),
        valid_presentation=summary('input_to_physical_presentation_us', 'presentation_valid'),
        scope='Same capture, native submission and physical feedback endpoints; every probe retained, invalid/missing explicit.')
    (root.parent / 'input-probes.jsonl').write_text(''.join(json.dumps(row) + '\n' for row in probes))
    (root.parent / 'input-endpoints.json').write_text(json.dumps(result, indent=2) + '\n')
    return result
