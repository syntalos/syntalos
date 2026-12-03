#!/usr/bin/env python3
#
# Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
#
# SPDX-License-Identifier: LGPL-3.0+

"""Generate the C++ API documentation using MrDocs.

We write a copy of the Meson compilation database first, which only contains
the translation units we actually want documentation for (so MrDocs does not
parse every module), and then run MrDocs on that.
The -MD/-MF flags are dropped from the commands, as MrDocs would otherwise write
dependency files into the build directory.
"""

import os
import sys
import json
import shlex
import shutil
import argparse
import subprocess

# options to generate dependency files, which take a value as next argument
_DEP_OPTS_WITH_VALUE = {'-MF', '-MQ', '-MT'}
# options to generate dependency files without value
_DEP_OPTS = {'-MD', '-MMD'}
# options which take a path, either as next argument or appended directly
_PATH_OPTS = ('-isystem', '-iquote', '-idirafter', '-I')


def _drop_depfile_args(args):
    new_args = []
    skip_next = False
    for arg in args:
        if skip_next:
            skip_next = False
            continue
        if arg in _DEP_OPTS:
            continue
        if arg in _DEP_OPTS_WITH_VALUE:
            skip_next = True
            continue
        new_args.append(arg)

    return new_args


def _absolutize_path_args(args, workdir, src_fname):
    """Make the source file and include paths in a compiler command absolute.

    MrDocs (as of 0.8.0) silently drops all symbols of a translation unit if
    its source file is passed with a relative path, so we can't just use the
    relative paths Meson writes into the compilation database.
    """

    def abspath(p):
        return os.path.normpath(os.path.join(workdir, p))

    new_args = []
    expect_path = False
    for arg in args:
        if expect_path:
            new_args.append(abspath(arg))
            expect_path = False
            continue
        if arg in _PATH_OPTS:
            new_args.append(arg)
            expect_path = True
            continue

        for opt in _PATH_OPTS:
            if arg.startswith(opt) and len(arg) > len(opt):
                arg = opt + abspath(arg[len(opt) :])
                break
        else:
            if not arg.startswith('-') and abspath(arg) == src_fname:
                arg = src_fname
        new_args.append(arg)

    return new_args


def write_compile_db(build_root, input_dirs, out_fname):
    """Write a cleaned compilation database for the given input directories."""

    with open(os.path.join(build_root, 'compile_commands.json'), 'r') as f:
        entries = json.load(f)

    input_dirs = [os.path.join(os.path.realpath(d), '') for d in input_dirs]
    result = []
    seen_files = set()
    for e in entries:
        src_fname = os.path.normpath(os.path.join(e['directory'], e['file']))
        if not any(src_fname.startswith(d) for d in input_dirs):
            continue
        # some sources are compiled into multiple targets, we only need them once
        if src_fname in seen_files:
            continue
        seen_files.add(src_fname)

        args = e['arguments'] if 'arguments' in e else shlex.split(e['command'])
        args = _drop_depfile_args(args)
        args = _absolutize_path_args(args, e['directory'], src_fname)
        result.append(
            {
                'directory': e['directory'],
                'file': src_fname,
                'arguments': args,
            }
        )

    if not result:
        print('No translation units found for the selected input directories!', file=sys.stderr)
        return False

    with open(out_fname, 'w') as f:
        json.dump(result, f, indent=1)
    print(f'Wrote compilation database with {len(result)} translation units.')
    return True


def main():
    parser = argparse.ArgumentParser(description='Generate C++ API documentation with MrDocs.')
    parser.add_argument('--mrdocs', default='mrdocs', help='The MrDocs executable to use.')
    parser.add_argument('--config', required=True, help='MrDocs configuration file.')
    parser.add_argument('--build-root', required=True, help='Meson build root directory.')
    parser.add_argument('--workdir', required=True, help='Directory for temporary data.')
    parser.add_argument('--output', required=True, help='Output directory for the documentation.')
    parser.add_argument(
        '--input', action='append', required=True, help='Source directory to document.'
    )
    args = parser.parse_args()

    os.makedirs(args.workdir, exist_ok=True)
    cdb_fname = os.path.join(args.workdir, 'compile_commands.json')
    if not write_compile_db(args.build_root, args.input, cdb_fname):
        return 1

    # start with a clean output directory, so no stale pages are left over
    if os.path.isdir(args.output):
        shutil.rmtree(args.output)

    cmd = [
        args.mrdocs,
        '--config=' + os.path.realpath(args.config),
        '--compilation-database=' + cdb_fname,
        '--output=' + os.path.realpath(args.output),
    ]
    print(' '.join(shlex.quote(c) for c in cmd), flush=True)
    r = subprocess.run(cmd, cwd=args.workdir)
    if r.returncode != 0:
        return r.returncode

    print(f'API documentation written to: {os.path.join(args.output, "index.html")}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
