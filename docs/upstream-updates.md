<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Updating upstream dependencies

CEF's even Chromium milestones are Alloy's regular update points, roughly once
a month. Update when a CEF branch and a published Brave Core release name the
same four-part Chromium tag. Take matched security point releases on the current
branch between milestones. If the tags differ, wait for a match. Expediting
out-of-band Chromium security fixes is tracked separately.

## Discover and check out matching pins

Run from the Alloy repository in the assigned cloud build VM:

```sh
python3 tools/check_upstream_pins.py
python3 tools/check_upstream_pins.py --target <chromium-tag> --write candidate-pins.json
```

`--json` gives machine-readable output. `--branches` limits discovery to the
listed CEF branch heads. `--check` exits 0 if there is no newer match, 2 when
there is one, and 1 on error. The checker writes no file unless asked. Compare
the candidate with [`pins.json`](../pins.json) before using it. Of Brave, only
releases whose name begins with "Release" count. One that is still a prerelease
is named as "not final yet" and never selected.

Review Brave's Node and pnpm requirements and the pinned `brave_depot_tools`
revision. The checker retains compatible versions and reports any proposed
changes. Brave may leave depot_tools unpinned upstream; in that case Alloy's
explicit pin carries forward for qualification. The separate CEF depot_tools
revision is shown for reference. Refresh the cloud build image with the exact
Node and pnpm pins when they change; refresh the checkout/template when the
source or depot_tools revisions change. Follow the
[build guide](../tools/README.md) for the prerequisites.

Use a fresh owned cloud workspace with the candidate pins in `repo/pins.json`.
Do not sync a checkout that already has Alloy's patches or apply state.
From the new workspace root (`/home/builder/work/alloy`):

```sh
export TMPDIR=/home/builder/work/tmp
export PYTHONDONTWRITEBYTECODE=1
python3 repo/tools/alloy_checkout.py --root src
python3 repo/tools/alloy_apply.py --root src --triage --report evidence/triage.json
```

## Rebase in apply order

Triage runs on a scratch mirror of the current checkout. It lists clean,
offset, three-way and conflicting patches by stage, along with any pruning
errors. It leaves both `src/` and apply state untouched. Use an uncomposed
checkout for a rebase assessment: already-applied patches can look like
conflicts, and a skipped conflict can affect patches depending on it. Use the
per-patch diagnostics to find the first failure in a dependent stack.

1. Record the initial CEF patch counts, update `cef_baseline` and
   `cef_resolutions` in [`patches/series.json`](../patches/series.json), and
   rebase the Chromium, Brave Core and CEF composition patches. Update
   `final_files` to match the reconstructed files before pruning. If triage
   reports an unset CEF patch condition, resolve it and rerun triage before
   recording the baseline. Such patches are reported as conflicts and do not
   change the scratch tree.
2. Re-run triage, then rebase the Chromium, Brave Core and CEF `after-prune`
   patches against the pruned tree, in series order. Run the full applier
   without `--triage` on the fresh workspace and check `evidence/apply.json`.
   A second apply must touch zero source files.
   Files of `src/` that replace an upstream file are listed as `replaced_files` in
   `series.json`. The applier stops when upstream has moved or removed one of
   them: move ours to the new place, merge upstream's changes and correct the list.
3. If the CEF public headers changed, run `src/cef/tools/translator.py` with
   `--root-dir` pointing to the prepared CEF tree, then run
   `src/cef/tools/version_manager.py -c --fast-check` from that tree. Follow
   the [experimental API verification steps](experimental-api.md#sdk-verification)
   to rebaseline the experimental Linux API hash when it changes.

## Qualify Verify and Release

1. Build both configurations with [`alloy_build.py`](../tools/alloy_build.py)
   and run the native suites and smoke checks in the [build guide](../tools/README.md).
   Run `python3 -m unittest discover -s repo/tools/tests -v`, which includes
   [`test_pin_consistency.py`](../tools/tests/test_pin_consistency.py).
2. Run [`guest_acceptance.py`](../tools/guest_acceptance.py) against the Verify
   and Release builds, keeping separate evidence. Require the CPU and SDK
   example checks; run the real-device hardware acceptance on Ark.
3. Update the Chromium tag in the [README](../README.md), and keep the API hash
   there, in the [experimental API guide](experimental-api.md), and in
   [`package_sdk_linux.py`](../tools/package_sdk_linux.py) in sync. Package the
   Release SDK with `package_sdk_linux.py` and verify its `VERSION.json`, Linux
   API hash, and archive checksum before publishing.

## What to look at next time

Lessons of the update from Chromium 158 to 160. None of these showed as a conflict.

1. **Files that stay behind.** Upstream moved the ad-block engine, and our files at
   the old path would no longer have been built. The applier stops now, see
   `replaced_files` above. Patches need the same look: when a file in a patch is
   gone, find where its code went.
2. **Helpers that move away from Alloy-style tabs.** Brave moved its helpers from a
   function that ran for every tab to one that runs only for tabs of Chrome windows.
   Compare the lists of tab helpers of both versions, for Chromium and for Brave.
3. **Clean patches that do not compile.** A patch can apply and still call a function
   with the old arguments, include a file that moved or use a name that is gone.
   Generate the build files, check every include, and let the compiler read each
   patched file before the long build.
4. **Defaults by list, not by name.** Make a complete list of the features that are on
   now and were not before, from the source, with every way to write a default
   (`base::FEATURE_ENABLED_BY_DEFAULT`, a constant of the file, Brave's overrides).
   Give each one a line: what it does, and its state in Alloy.
   Do the same for what went off: a page interface that Brave now hides showed only in
   a permission test. And for switches: compare the names in every `*switches*.cc`,
   because nothing fails when a program is started with one that is gone.
5. **What a page sees, not what the source says.** `page_outcome_probe.py --case script`
   writes every name that a page can reach. Compare it with the list of the last
   release, which the probe makes with `--sdk`. In this update the source, the generated
   file and our own list all said that an interface for assistants was off, and pages
   had it: Brave turns features on by name, in
   `brave/base/compile_overridden_features.inc`.
6. **Checks that become fatal in Chromium 163.** About 40 checks in
   `ui/accessibility/ax_tree.cc` judge trees that pages send. Today only verification
   builds end there; from 163 on the product does too. Our patch
   `chromium/0293` must cover them first. The same holds for every check with
   `NotFatalUntil::M163`, about 4,000 of them: in Alloy's product they are not fatal
   before the version they name (`chromium/0367`), and then they are, for everybody.
   Verification builds end at each of them today. Our Verify rounds until then are the
   time to find ours: look for the cause of every one that turns red.
