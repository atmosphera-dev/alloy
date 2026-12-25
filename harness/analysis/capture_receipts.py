# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Side-effect-free parsing and lossless validation of terminal tcpdump stats."""
import re

COUNTERS = (
    ('captured', 'captured'),
    ('received_by_filter', 'received by filter'),
    ('dropped_by_kernel', 'dropped by kernel'),
)
STATISTIC = re.compile(r'\b(?:captured|received by filter|dropped by kernel)\b')


def parse_capture_receipt(text):
    """Return all terminal counters, or raise ValueError for invalid evidence.

    Diagnostics may precede the statistics. Once statistics start, exactly one
    ordered three-line block must end the log, including its final newline.
    """
    if not text:
        raise ValueError('missing terminal capture statistics')
    if not text.endswith('\n'):
        raise ValueError('incomplete final capture log line')
    lines = text.split('\n')[:-1]
    start = next((index for index, line in enumerate(lines) if STATISTIC.search(line)), None)
    if start is None:
        raise ValueError('missing terminal capture statistics')
    block = lines[start:]
    if len(block) < len(COUNTERS):
        raise ValueError('incomplete terminal capture statistics: expected three counters')
    counters = {}
    for line, (key, label) in zip(block, COUNTERS):
        match = re.fullmatch(r'([0-9]+) packets? ' + label, line)
        if match is None:
            raise ValueError(f'malformed or out-of-order {label} statistic: {line!r}')
        try:
            counters[key] = int(match[1])
        except ValueError as error:
            raise ValueError(f'malformed {label} counter: cannot parse decimal integer') from error
    if len(block) > len(COUNTERS):
        if any(STATISTIC.search(line) for line in block[len(COUNTERS):]):
            raise ValueError('duplicate or conflicting terminal capture statistics')
        raise ValueError('unexpected trailing data after terminal capture statistics')
    return counters


def validate_capture_receipt(text):
    """Return report-ready numeric evidence and a precise lossless-gate error."""
    try:
        counters = parse_capture_receipt(text)
    except ValueError as error:
        return dict(counters=None, error=str(error))
    dropped = counters['dropped_by_kernel']
    return dict(counters=counters,
                error=f'nonzero kernel drops: {dropped}' if dropped else None)


def collect_capture_receipts(campaign, lanes):
    """Validate every final capture log; return named receipts and gate failures."""
    receipts = {}
    failures = []
    for path in [campaign / 'uplink.log', campaign / 'nflog.log',
                 *[campaign / lane / 'tcpdump.log' for lane in lanes]]:
        receipt = validate_capture_receipt(path.read_text() if path.exists() else None)
        receipts[str(path.relative_to(campaign))] = receipt
        if receipt['error']:
            failures.append('capture receipt ' + str(path) + ': ' + receipt['error'])
    return receipts, failures
