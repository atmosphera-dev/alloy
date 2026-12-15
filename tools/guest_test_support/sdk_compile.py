# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Compile a public C++ SDK consumer with the selected CEF build's toolchain."""
import subprocess


def compile_consumer(source, binary, out, evidence, *, support=()):
    src = out.parents[1]
    clang = src / 'third_party/llvm-build/Release+Asserts/bin/clang++'
    sysroot = '--sysroot=build/linux/debian_bullseye_amd64-sysroot'
    libcxx = out / 'obj/buildtools/third_party'
    objects = [evidence / f'{unit.stem}.o' for unit in (source, *support)]
    compile_flags = [
        clang, sysroot, '-nostdinc++', '-std=c++23',
        '-isystem', 'third_party/libc++/src/include', '-Ibuildtools/third_party/libc++',
        '-I', out / 'gen/cef', '-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE',
        '-fno-rtti', '-fno-exceptions', '-I.', '-Icef', '-DWRAPPING_CEF_SHARED',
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
            result = subprocess.run(command, cwd=src, stdout=stream, stderr=subprocess.STDOUT)
            if result.returncode:
                raise RuntimeError(f'{source.name} build exited {result.returncode}; see {log}')
