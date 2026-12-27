<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Status API

`include/alloy/alloy_status.h` is experimental. Use the C headers or the C++
wrapper generated for the same SDK as `libcef`. Each result is a copy; holding
it does not hold the profile, view, or session open.

## Bundled-data readiness (API #6)

On regular browser UI, use `AlloyGetDataReadiness(context)` and
`AlloyObserveDataReadiness(context, observer)`. In an active guest, use
`session->GetDataReadiness(callback)` and
`session->ObserveDataReadiness(observer)`. The guest answers from its own
browser process and context. A successful queue operation is not a successful
read; the completion can return NULL. Guest callbacks run on the serialized
client sequence.

The snapshot reports AdBlock resources, filter catalog, filters, local data
files, and spellcheck dictionaries. Shared resources are process-owned. For an
explicit context, bundled filter readiness comes from its own AdBlock owner.
Dictionary states and language tags come from the context's native spellcheck
service. States distinguish not configured, invalid directory, loading, ready,
and failed. Generations belong to the provider or dictionary; an absent version
is an empty string. An accepted directory alone does not make a provider ready.

Observe changes, then read the current snapshot. Observers receive the latest
copy and can see several native changes at once. Replacement, NULL unbind, and
session close retire undelivered notifications; callbacks already in flight can
finish.

## Capability discovery (API #5)

`AlloyQueryCapability(capability)` reports engine support and a diagnostic reason
for a non-available capability. An initialized regular engine requires browser
UI; before startup this call can read process evidence without a browser.
Build flags, composition, protected guest admission and startup preflight,
and real bundled-data readiness determine availability. An engine-wide query
does not replace a guest's negotiated PREPARED capabilities. Guest GPU
evidence is from the last protected startup that tested an adapter.
`ALLOY_CAPABILITY_GUEST_DEVTOOLS` and `ALLOY_CAPABILITY_GUEST_CERTIFICATES`
follow guest admission like `ALLOY_CAPABILITY_GUEST_MODE`; see
[guest DevTools](guest-devtools.md) and
[untrusted certificates](guest-certificates.md). For regular
in-process OSR views on Linux, `ALLOY_CAPABILITY_REGULAR_GPU_FRAMES` reports
`AVAILABLE` only when `--ozone-platform=headless`, a valid
`--alloy-headless-render-node`, active GPU compositing, and a passing native
GBM/EGL copier probe are all present; it reports `UNSUPPORTED_COMPOSITION` in a
guest runtime and `COMPILED_OUT` off Linux. When those prerequisites are met,
each query runs a live native copier `Initialize()` and `Probe()` on browser
UI, so callers should cache the result rather than polling continuously; this
probe can also be stricter than `AlloyBindBrowserGpuFrames`, which relies on
copy-failure fallback instead of running `Probe()` at bind time. See
[regular-view GPU frames](regular-gpu-frames.md).

## Effective protection (API #7)

On regular browser UI, `AlloyGetEffectiveProtection(context, origin, browser,
frame)` reads HTTP(S) origin settings. Pass a browser for its main document,
or a frame for its exact committed document. A supplied document must be
active and match the origin and context. `view->GetEffectiveProtection(origin,
callback)` reads from an active guest view in its own process. It uses the
active main document when its origin matches and otherwise reads origin
settings.

The snapshot reports effective Shields, AdBlock and fingerprint modes,
script blocking, unpartitioned cookie blocking, bundled AdBlock readiness,
accepted custom filters and the attached embedded-state scope. An active
document read uses its outer Shields settings and captured cookie exception.
There are no farbling seeds or phishing-list claims in this API.
