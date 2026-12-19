<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Alloy

Alloy is a privacy-first browser engine for embedding in applications. It is
built from Chromium, Brave and the Chromium Embedded Framework (CEF).

Alloy powers Wakaba, a browser for kids, but is not specific to it: Alloy
provides the mechanisms, and the embedding application chooses the policy.

## What it does

- **No automatic phone-home traffic.** The [network guard](docs/guard-api.md)
  blocks unsolicited browser background traffic and exposes typed traffic
  classes, traffic toggles, transient block notices and deny-only parental
  policy. Product builds keep no request or block history or logs.
- **Embedder-selected blocking lists.** The application supplies its own
  [data directory](docs/data-directory.md) with `--alloy-data-dir`. Alloy ships
  no lists or dictionaries and downloads none automatically. The
  [status API](docs/status-api.md) reports bundled-data readiness, engine
  capabilities and effective protection.
- **Three profile modes.** [Request contexts](docs/profile-modes.md) can
  refuse site storage (stateless), keep it in RAM (memory-only), or use an
  encrypted profile unlocked by a password, OS keyring or embedder key
  provider. [Site records](docs/site-records.md) can be listed and deleted by
  registrable domain and support decay when unused. Encrypted profiles also
  support [auto-lock](docs/profile-auto-lock.md).
- **Guest mode.** Each [Linux guest session](docs/guest-mode.md) runs in an
  isolated process group, with Landlock write containment in protected mode
  and no inherited desktop display or session bus access. GUI and windowless
  embedders can stream video without a display (DMA-BUF when available,
  shared-memory CPU frames otherwise) and PCM audio, bridge accessibility,
  and supply integration providers for native UI, clipboard and files.
- **Media capture.** One [capture API](docs/capture.md) (`alloy_capture.h`)
  lets the app supply microphone, camera and display capture to regular and
  guest views, with Chromium APM microphone echo cancellation.
- **App networking and input.** Apps can make
  [purpose-declared requests and downloads](docs/app-network.md) in regular
  profiles, subject to the guard. A
  [shared Linux input seat](docs/shared-input.md) routes keyboard and pointer
  input to regular off-screen views and guest streams.

## Status

Alloy 0.1.0 is pre-release. The Linux x64 SDK is ready for validation. The
`Alloy*` API is experimental and may change. Use the headers, wrapper and
runtime from the same build and follow the
[experimental API hash check](docs/experimental-api.md).

Limits:

- Linux x64 only.
- Regular CEF embedders can use off-screen rendering (OSR) or Alloy-style
  windows. Chrome-style windows and `chrome://settings` are unavailable.
- Unsupported Chrome-hosted and background-service APIs have been removed
  from the SDK. The [133-entry CEF compatibility table](docs/cef-compatibility.md)
  lists what's removed, what remains available with qualifications and what
  is restricted at runtime.

Upstream versions are pinned in [`pins.json`](pins.json).

## Repository layout

| # | Path | Contents |
|---|---|---|
| 1 | `patches/` | Patches to Chromium, brave-core and CEF; [`series.json`](patches/series.json) sets their order |
| 2 | `src/` | Alloy's own sources, overlaid onto the upstream checkout |
| 3 | `tools/` | Checkout, apply, build, test and packaging tools |
| 4 | `harness/` | Phone-home regression harness (verification builds only) |
| 5 | `docs/` | Design notes and API guides |

## Building

See [`tools/README.md`](tools/README.md). Builds/tests run inside the assigned
DigitalOcean guest `alloy-do-build`, not the source host. The tools support
`/home/builder/work/alloy` and `/home/builder/work/alloy-b`, each with this
repository delivered to its own `repo/`. For an already-prepared lane-B checkout,
run inside that guest from `/home/builder/work/alloy-b`:

```sh
export TMPDIR=/home/builder/work/alloy-b/tmp
export PYTHONDONTWRITEBYTECODE=1
python3 repo/tools/alloy_apply.py --root src --report evidence/apply.json
python3 repo/tools/alloy_build.py --config release   # product build
python3 repo/tools/smoke.py --out src/out/Release_Alloy --local-fixture
python3 repo/tools/alloy_build.py --config verify    # verification build
python3 repo/tools/smoke.py --out src/out/Verify_Alloy --local-fixture
```

A full build takes several hours; later builds are incremental.

To assemble the redistributable Linux x64 SDK from the Release build, run in
the same cloud build VM and workspace:

```sh
python3 repo/tools/package_sdk_linux.py --destination sdk
```

The resulting `alloy-0.1.0-linux-x64.tar.zst` contains headers under `include/`,
wrapper sources under `libcef_dll/` with a CMake build, runtime binaries in
`lib/`, resources in `Resources/`, `VERSION.json` and `LICENSES/`. A SHA-256
checksum is written alongside the archive. See the
[SDK usage guide](tools/sdk_linux/README.md) for linking and runtime layout.

## License

Alloy's own material is licensed under
[LGPL-3.0-or-later](LICENSE.md). Patches keep their upstream licenses:
Chromium and CEF under BSD-3-Clause, brave-core under MPL-2.0. See
[`LICENSE.md`](LICENSE.md) and [`REUSE.toml`](REUSE.toml).
