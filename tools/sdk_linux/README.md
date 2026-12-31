# Alloy 0.3.7-beta.1 SDK for Linux x64

`VERSION.json` identifies the Chromium source pin, the generated CEF version
and commit, and the Linux experimental API hash. Compile and run with headers,
wrapper and binaries from the same SDK. This is an experimental Alloy API.

Verify the archive with `sha256sum -c alloy-0.3.7-beta.1-linux-x64.tar.zst.sha256`,
then unpack it with `tar --zstd -xf alloy-0.3.7-beta.1-linux-x64.tar.zst`.

For C, include `include/capi/...` with the SDK root on the include path.
Define `CEF_API_VERSION=CEF_EXPERIMENTAL` and link `lib/libcef.so`. After
linking, check `cef_api_hash(CEF_API_VERSION, 0)` against
`CEF_API_HASH_PLATFORM` before using Alloy entry points. A null result or a
different hash means the application and library are incompatible.

For C++, add the SDK to your CMake project with
`add_subdirectory("/path/to/alloy-0.3.7-beta.1-linux-x64" alloy-sdk)`. Link your
application target to `Alloy::wrapper`. This compiles `libcef_dll_wrapper`
from the shipped sources and links the matching `libcef.so`. Use CMake 3.20+
and a Linux compiler with C++20 support. For a wrapper-only build, run
`cmake -S /path/to/alloy-0.3.7-beta.1-linux-x64 -B sdk-build` and then
`cmake --build sdk-build --target libcef_dll_wrapper`.

Place the application or its CEF subprocess executable in `lib/`, and
preserve the relative layout of `lib/` and `Resources/`. Install a library
search path for `lib/` (for example, `$ORIGIN` when the executable is in
`lib/`). Keep `alloy_guest_host`, `alloy_guest_engine`, and `libcef.so` as
siblings. The distribution uses the system's Linux runtime libraries.

Guest sessions require Chromium's Linux user-namespace sandbox. On systems
with AppArmor's restricted user namespaces, substitute the installed app,
bootstrap and engine paths and a unique profile name in
`packaging/alloy-guest.apparmor.in`, then install it via your system package
or administrator. Guest sessions do not use the included `chrome-sandbox`.
For regular CEF on systems using its setuid sandbox, install `chrome-sandbox`
using the distribution's root-owned sandbox setup.

`Resources/` contains runtime packs, ICU data and locales. Embedders supply
their own optional Alloy filter and dictionary data. See `LICENSES/` for
copyright, license and third-party notice information.
