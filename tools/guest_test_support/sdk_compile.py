# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Compile a public C++ SDK consumer with the selected CEF build's toolchain."""
import subprocess


def compile_consumer(source, binary, out, evidence, *, support=(), sdk_root=None, env=None):
    src = out.parents[1]
    clang = src / 'third_party/llvm-build/Release+Asserts/bin/clang++'
    sysroot = '--sysroot=build/linux/debian_bullseye_amd64-sysroot'
    libcxx = out / 'obj/buildtools/third_party'
    objects = [evidence / f'{unit.stem}.o' for unit in (source, *support)]
    include_flags = ['-Ibuildtools/third_party/libc++', '-I', out / 'gen/cef', '-I.', '-Icef']
    if sdk_root is not None:
        # Standalone examples must not resolve headers through the source tree.
        # Record non-system dependencies so the caller can check their origins.
        include_flags = ['-isystem', 'buildtools/third_party/libc++', '-I', sdk_root, '-MMD']
    compile_flags = [
        clang, sysroot, '-nostdinc++', '-std=c++23',
        '-isystem', 'third_party/libc++/src/include',
        *include_flags, '-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE',
        '-fno-rtti', '-fno-exceptions', '-DWRAPPING_CEF_SHARED',
        '-DCEF_API_VERSION=999999',
    ]
    link_command = [
        clang, sysroot, '-nostdlib++', '--ld-path=buildtools/third_party/mold/cipd/mold',
        *objects, out / 'obj/cef/libcef_dll_wrapper.a',
        libcxx / 'libc++/libc++.a', libcxx / 'libc++abi/libc++abi.a',
        '-L', out, '-lcef', '-ldl', '-lpthread', '-lrt', f'-Wl,-rpath,{out}', '-o', binary,
    ]
    log = evidence / 'build.log'
    commands = [[*compile_flags, '-c', unit, '-o', obj]
                for unit, obj in zip((source, *support), objects, strict=True)]
    with log.open('x') as stream:
        for command in (*commands, link_command):
            print(' '.join(map(str, command)), file=stream, flush=True)
            result = subprocess.run(command, cwd=src, env=env, stdout=stream, stderr=subprocess.STDOUT)
            if result.returncode:
                raise RuntimeError(f'{source.name} build exited {result.returncode}; see {log}')
