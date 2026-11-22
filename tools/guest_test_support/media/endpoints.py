# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Retain every probe and both native endpoints; invalid is not missing data."""
import json
from .coverage import contains


def export(events, root, valid_intervals):
    from .analyze import rows
    clicks = [row for row in events if row['event'] == 'click-queued'][1:]
    frames = {row['sequence']: row for row in events if row['event'] == 'frame'}
    commits = [row for row in rows(root / 'display.jsonl') if row['event'] == 'surface-commit']
    by_commit = {row['commit']: row for row in commits}
    shown, previous = [], False
    for row in rows(root / 'presented.jsonl'):
        if row['response'] != previous:
            shown.append(row)
        previous = row['response']
    receipts = {row['id']: row for row in events if row['event'] == 'interaction' and row.get('kind') == 'pointer'}
    changes, previous = [], False
    for frame in sorted(frames.values(), key=lambda row: row['sequence']):
        if frame['response'] != previous:
            changes.append(frame)
        previous = frame['response']
    probes = []
    for i, click in enumerate(clicks):
        start = click['capture_us']
        end = clicks[i + 1]['capture_us'] if i + 1 < len(clicks) else float('inf')
        expected = i % 2 == 0
        receipt = receipts.get(click['id'])
        next_receipt = receipts.get(clicks[i + 1]['id']) if i + 1 < len(clicks) else None
        change = next((frame for frame in changes if receipt and frame['capture_us'] >= receipt['dispatch_us'] and
                       (not next_receipt or frame['capture_us'] < next_receipt['dispatch_us']) and
                       frame['response'] == expected), None)
        eligible = [row for row in commits if change and start <= row['submitted_app_us'] < end and
                    row.get('picture_sequence', -1) >= change['sequence'] and
                    frames.get(row.get('picture_sequence'), {}).get('response') == expected]
        committed = min(eligible, key=lambda row: row['submitted_app_us']) if eligible else None
        presented = next((row for row in shown if start <= row['app_us'] < end and row['response'] == expected), None)
        presented_commit = by_commit.get(presented['commit']) if presented else None
        probe = dict(probe=i + 1, click=click, pointer_down_receipt=receipt,
            source_transition=change, first_response_commit=committed,
            first_response_frame=frames.get(committed.get('picture_sequence')) if committed else None,
            first_physical_response=presented, commit_of_first_physical_response=presented_commit,
            first_presented_frame=frames.get(presented.get('picture_sequence')) if presented else None,
            input_to_commit_us=committed['submitted_app_us'] - start if committed else None,
            input_to_presented_picture_commit_us=presented_commit['submitted_app_us'] - start if presented_commit else None,
            input_to_physical_presentation_us=presented['app_us'] - start if presented else None,
            missing_commit=committed is None, missing_presentation=presented is None,
            commit_valid=bool(committed and contains(valid_intervals, start, committed['submitted_app_us'])),
            presentation_valid=bool(presented and contains(valid_intervals, start, presented['app_us'])))
        probes.append(probe)

    def summary(key, validity=None):
        values = sorted(row[key] for row in probes if row[key] is not None and (not validity or row[validity]))
        return dict(samples=len(values), p95_us=values[min(len(values)-1, int(len(values)*.95))] if values else None,
                    max_us=max(values) if values else None, values=values)
    result = dict(probes=len(probes), missing_commit=sum(row['missing_commit'] for row in probes),
        missing_presentation=sum(row['missing_presentation'] for row in probes),
        raw_commit=summary('input_to_commit_us'), raw_presentation=summary('input_to_physical_presentation_us'),
        valid_commit=summary('input_to_commit_us', 'commit_valid'),
        valid_presentation=summary('input_to_physical_presentation_us', 'presentation_valid'),
        scope='Same capture, native submission and physical feedback endpoints; every probe retained, invalid/missing explicit.')
    (root.parent / 'input-probes.jsonl').write_text(''.join(json.dumps(row) + '\n' for row in probes))
    (root.parent / 'input-endpoints.json').write_text(json.dumps(result, indent=2) + '\n')
    return result
