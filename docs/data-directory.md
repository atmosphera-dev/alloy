<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Embedder data directory

Alloy ships no filter lists or dictionaries and downloads none. The embedding
application chooses, distributes and updates this policy input independently
of the engine. Wakaba's `wakaba-lists` repository is one such input, not an
Alloy dependency.

Pass `--alloy-data-dir=/absolute/path` on the browser command line before
`CefInitialize`, or append it in `CefApp::OnBeforeCommandLineProcessing` for
the browser process. Validation uses the final browser command line after that
callback. If CEF's `command_line_args_disabled` setting is enabled, supply the
switch in the callback. Subprocesses do not need the switch.

With no switch, Alloy starts without component filter lists, local data,
QueryFilter or a Hunspell dictionary. There is no fallback beside `libcef.so`,
in the profile, or in the working directory. An explicitly empty, relative,
missing, non-directory, unreadable or unsearchable path stops startup with a nonzero result
before any page loads. A supplied directory must stay readable and unchanged
for the process lifetime. Alloy treats its files as read-only application data.

## Layout

Paths below are relative to the supplied directory. The layout and file formats
match the pinned Brave/Chromium providers:

| # | Path | Contract |
|---|---|---|
| 1 | `lists/catalog/list_catalog.json` | Brave catalog array; each entry supplies its UUID, title, default-enabled policy, permission mask and `list_text_component` public key/component ID |
| 2 | `lists/resources/resources.json` | Brave adblock resource array; `[]` is valid when no scriptlets/resources are used |
| 3 | `lists/components/<crx id>/list.txt` | Adblock text for each enabled catalog component, addressed by the CRX ID derived from its public key |
| 4 | `lists/local-data/1/query-filter.json` | QueryFilter rule array with `include`, `exclude` and `params` fields |
| 5 | `lists/local-data/1/` | Other Brave local-data files, such as `debounce.json`, `clean-urls.json`, `clean-urls-permissions.json`, `https-upgrade-exceptions-list.txt`, `request-otr.json` and `webcompat-exceptions.json`, for the corresponding consumers |
| 6 | `dictionaries/<language-version>.bdic` | Chromium Hunspell dictionaries, for example `en-US-10-2.bdic` for the pinned English provider |

The lists are read after startup, once per context. Pages that are opened
earlier wait: their requests and what they hide are decided when the lists are
there. An app needs no waiting of its own.

Startup validates the directory itself, not each optional payload. Missing or
invalid individual files retain their native provider's unavailable-data
behavior; they never trigger downloads, and no page waits for
them forever. Only supplied catalog entries are
registered. Dictionary contents are not copied into the profile.
The embedder owns licensing and distribution of its selected data.

## Compiled-filter cache

Without the switch, Alloy does not load compiled filters from legacy DAT or
profile-owned snapshot caches, including in a profile that previously used
lists. Existing cache files are left intact.

With a directory, every kind of profile works in the same way. At each start the
lists are read. The compiled engine from an earlier start is used only if it was
made from the same input: the same rules and permissions in the same order, the
same settings of the blocker, locale and engine format. Otherwise the lists are
compiled, and the result replaces the stored one. So an app that ships other
lists gets them at its next start.

The order is fixed: bundled lists as in the catalog, then the rules of the user,
then subscriptions by their address. It does not matter which file is read first.
A list that is switched on while the app runs is the last of its kind until the
next start, which then compiles once more. If lists contradict each other, their
order decides nothing about blocking or hiding: an exception beats a block,
`$important` beats an exception, and `$badfilter` takes a rule away. Only between
several redirects with the same priority the order can decide.

| Profile | Where the compiled engines are |
|---|---|
| On the disk, without a password | `adblock_cache/engine0.snapshot` and `engine1.snapshot` in the initial profile directory |
| Encrypted | encrypted, in the profile |
| Memory, stateless, or a process without a disk | nowhere: the lists are compiled once for each context |

A file in `adblock_cache` that is missing, damaged or made from other input counts
as not there. The folder can be deleted at any time while the app does not run.
The cache is off in AdBlock debug mode and without the feature `AdblockDATCache`,
which is on by default.

Up to 0.3.5 profiles without a password had `engine0.dat` and `engine1.dat` there.
They were loaded without a look at the lists, and since 0.3.4 no page loaded from
the second start on. These files are not read any more and are deleted.

Sources: `ad_block_dat_cache_manager.cc` (`PackSnapshotFile`, `UnpackSnapshotFile`),
`ad_block_service.cc` (`SnapshotConfiguration`, `AdBlockPreferenceValues`,
`SourceProviderObserver::OnFilterSetCreated`) and `profile_filter_storage.cc`.

## Test input

`tools/testdata/alloy-data/` is a small fixture with three synthetic tracker
rules, one `fbclid` QueryFilter rule, an empty resource set and the unmodified
Chromium English dictionary with its upstream license. It is neither a build
dependency nor a production list selection.

On the approved NUC, from `/home/builder/work/alloy`:

```sh
export TMPDIR=/home/builder/work/tmp
python3 repo/tools/probe_blocking.py --out src/out/Verify_Alloy \
  --alloy-data-dir="$PWD/repo/tools/testdata/alloy-data"
# No switch: tracker requests are not blocked and fbclid stays in the URL.
python3 repo/tools/probe_blocking.py --out src/out/Verify_Alloy
# Invalid input: nonzero startup, with no fixture page requested.
python3 repo/tools/probe_blocking.py --out src/out/Verify_Alloy \
  --alloy-data-dir=relative-data --expect-startup-failure
# Warm profile: first populate with lists, then restart without them.
python3 repo/tools/probe_blocking.py --out src/out/Verify_Alloy \
  --alloy-data-dir="$PWD/repo/tools/testdata/alloy-data" \
  --profile="$PWD/evidence/datadir-warm-profile"
python3 repo/tools/probe_blocking.py --out src/out/Verify_Alloy \
  --profile="$PWD/evidence/datadir-warm-profile"
```
