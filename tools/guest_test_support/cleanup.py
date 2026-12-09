# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Independent cleanup attempts for resources owned by a test harness."""
import json
import signal
import subprocess
import traceback


def cleanup_steps(*steps):
    errors = []
    for step in steps:
        try:
            step()
        except BaseException as error:
            errors.append(error)
    if errors:
        raise BaseExceptionGroup('Fixture cleanup failed after all attempts', errors)


def finalize_receipt(path, result, **steps):
    """Run named cleanup steps in order and write the verdict after all attempts.

    A step may return a cleanup receipt with its own `passed` check. Exceptions
    fail the verdict too; interrupts are propagated only after writing it.
    """
    errors = {}
    interrupts = []
    for name, step in steps.items():
        try:
            receipt = step()
            if receipt is not None:
                passed = receipt['passed']
                result[name] = receipt
                result['passed'] = bool(result['passed'] and passed)
        except BaseException as error:
            errors[name] = ''.join(traceback.format_exception(error, chain=False))
            if not isinstance(error, Exception):
                interrupts.append(error)
    if errors:
        result.update(passed=False, cleanup_errors=errors)
    path.write_text(json.dumps(result, indent=2) + '\n')
    if interrupts:
        raise BaseExceptionGroup('Harness cleanup interrupted', interrupts)


def stop_process(child, *, sig=signal.SIGTERM, resume=False, timeout=30):
    if child is None:
        return
    errors = []
    try:
        if child.poll() is None:
            try:
                if resume:
                    child.send_signal(signal.SIGCONT)
                if sig == signal.SIGTERM:
                    child.terminate()
                else:
                    child.send_signal(sig)
            except ProcessLookupError:
                pass
        try:
            child.wait(timeout=timeout)
        except subprocess.TimeoutExpired as error:
            errors.append(error)
            try:
                child.kill()
            except ProcessLookupError:
                pass
            child.wait(timeout=timeout)
    except BaseException as error:
        errors.append(error)
    if errors:
        raise BaseExceptionGroup('Owned process required forced cleanup or failed reaping', errors)
