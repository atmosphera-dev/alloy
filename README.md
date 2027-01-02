<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/alloy-logo-dark.webp">
    <img src="docs/images/alloy-logo-light.webp" alt="Alloy logo: a browser window that melts into liquid metal" width="200">
  </picture>
</p>

# Alloy

Alloy is an embeddable browser engine built on Chromium, Brave and the
Chromium Embedded Framework (CEF). It blocks unsolicited browser background
traffic and lets your application decide what sites can store, which filters
to use and when to run a browser in a separate process group.

**Alloy 0.3.10** is an experimental release. It targets **Linux x64 only** and
uses Chromium `158.0.8127.108`. Its API hash differs from earlier releases, so rebuild
an app that used one of those. Use this release to
validate the [`Alloy*` API](docs/experimental-api.md) before `1.0.0`; it may still
change.

## Get started

### Use the prebuilt SDK

Download `alloy-0.3.10-linux-x64.tar.zst` and its `.sha256` file from
[GitHub Releases](https://github.com/atmosphera-dev/alloy/releases).
In the download directory, verify the checksum before unpacking:

```sh
sha256sum -c alloy-0.3.10-linux-x64.tar.zst.sha256 && \
  tar --zstd -xf alloy-0.3.10-linux-x64.tar.zst
```

Use the headers in `include/`, wrapper and runtime from the same SDK. Do not
mix them with stock CEF or another Alloy build.

- **C++ (CMake 3.20+, C++20):** Add the unpacked SDK with
  `add_subdirectory("/path/to/alloy-0.3.10-linux-x64" alloy-sdk)` and link
  your target to `Alloy::wrapper`. CMake builds the wrapper from `libcef_dll/`
  and links the matching `lib/libcef.so`.
- **C:** Add the SDK root to your include path, use the headers under
  `include/capi/`, define `CEF_API_VERSION=CEF_EXPERIMENTAL` and link
  `lib/libcef.so`.

**Before calling Alloy APIs**, call `cef_api_hash(CEF_API_VERSION, 0)`.
Stop if the result is null or its contents differ from `CEF_API_HASH_PLATFORM`.
`VERSION.json` records the SDK's Linux x64 experimental API hash:

- 0.1.0 and 0.1.1: `9d46f6e01f966e6d39cff66ce2a643df3c95802e`
- 0.2.x: `221145a1e922d076fb4ffd26c47845c91299fcf6`
- 0.3.0: `5b500135044e681f45ca9c19b9bdf27f2fb13658`
- 0.3.1: `0b4bec006d6a082e19081636441d17f4760cc25c`
- 0.3.2: `65c1049cda24b88d4d23a5763ec883729ae583ed`
- 0.3.3 and 0.3.4: `e31d245eaade6daef23de77a89fdf2db5bed5641`
- 0.3.5 and 0.3.6: `63c2e713a1f05b8e53a301d89c63b4744da9eaad`
- 0.3.8 and 0.3.9: `99aca8fa557d29dcf6884415e3d8da6ea3a321e5`
- 0.3.10: `f5ab3f29def44c914c0f201eb4356f393f15a97f`
- 0.3.11: `537c2426f8d1a34613a1249df46c940d4248c94e`

Keep `lib/` and `Resources/` in their original relative layout. See the
[SDK guide](tools/sdk_linux/README.md) for executable placement, library
search paths and sandbox setup. The archive includes notices in `LICENSES/`.

### Build from source

Follow the [Linux build guide](tools/README.md) for the required build
environment, checkout, patching and build commands. [`pins.json`](pins.json)
fixes the upstream revisions and tool versions. A full build takes several
hours; subsequent builds are incremental.

To package the SDK and checksum from a Release build, run this from the
prepared workspace with this repository in `repo/`:

```sh
python3 repo/tools/package_sdk_linux.py --destination sdk
```

## Upstream updates

Alloy pins an exact Chromium release tag shared by Brave Core and CEF in
[`pins.json`](pins.json). We track CEF's even Chromium milestones, roughly
monthly, once both upstreams publish the same release tag. Between milestones,
we take matched security point releases on the current Chromium branch when
available. Expediting out-of-band Chromium security fixes is ongoing work.
See the [upstream update runbook](docs/upstream-updates.md).

## Embedding options

See [Building a browser](docs/building-a-browser.md) for end-to-end wiring
and multi-account designs.

- **In process:** Use `Cef*` for the browser lifecycle, off-screen rendering
  (OSR) or Alloy-style windows. Chrome-style windows and `chrome://settings`
  are unavailable. The [CEF compatibility table](docs/cef-compatibility.md)
  covers 133 exceptions, including removed APIs and runtime restrictions.
- **Guest mode:** Each [guest session](docs/guest-mode.md) runs in a separate
  browser process group with one memory-only or stateless context. Your app
  checks the achieved protection before accepting the session and presents
  streamed video and PCM audio. A guest view is not a remote `CefBrowser`.

## What your application controls

- **Network policy.** The [network guard](docs/guard-api.md) lets you toggle
  traffic classes, receive transient block notices and apply deny-only parental
  policies. Product builds keep no request or block history or logs.
- **Filter lists and dictionaries.** Supply an optional
  [data directory](docs/data-directory.md) with `--alloy-data-dir`. Alloy ships
  no lists or dictionaries and downloads none automatically. The
  [status API](docs/status-api.md) reports bundled-data readiness, engine
  capabilities and effective protection.
- **In-process storage.** [Request contexts](docs/profile-modes.md) can
  refuse site storage (stateless), keep it in RAM (memory-only), or use an
  [encrypted profile](docs/encrypted-profiles.md) unlocked with a password,
  OS keyring or [custom key provider](docs/profile-key-sources.md). You can
  list and delete [site records](docs/site-records.md) by registrable domain,
  [expire unused records](docs/profile-decay.md) and configure
  [auto-lock](docs/profile-auto-lock.md).
- **Media capture.** One [capture API](docs/capture.md) (`alloy_capture.h`)
  lets the app supply microphone, camera and display capture to regular and
  guest views, with Chromium APM microphone echo cancellation.
- **App networking and input.** Apps can make
  [purpose-declared requests and downloads](docs/app-network.md) in regular
  profiles, subject to the guard. A
  [shared Linux input seat](docs/shared-input.md) routes keyboard and pointer
  input to regular off-screen views and guest streams. On Linux headless Ozone
  with an explicit render node, regular OSR views can also bind
  [retainable GPU frame leases](docs/regular-gpu-frames.md) sharing
  `AlloyGpuBuffer` with guest streams.

## Repository layout

| # | Path | Contents |
|---|---|---|
| 1 | `patches/` | Patches to Chromium, brave-core and CEF; [`series.json`](patches/series.json) sets their order |
| 2 | `src/` | Alloy's own sources, overlaid onto the upstream checkout |
| 3 | `tools/` | Checkout, apply, build, test and packaging tools |
| 4 | `harness/` | Phone-home regression harness (verification builds only) |
| 5 | `docs/` | Design notes and API guides |

## License

Alloy's own material is licensed under
[LGPL-3.0-or-later](LICENSE.md). Patches keep their upstream licenses:
Chromium and CEF under BSD-3-Clause, brave-core under MPL-2.0. See
[`LICENSE.md`](LICENSE.md) and [`REUSE.toml`](REUSE.toml).
