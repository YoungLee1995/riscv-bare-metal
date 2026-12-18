#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Prepare an offline Meson environment from the upstream vendored wheel."""

from pathlib import Path
import sys
import venv
import zipfile


def main():
    directory = Path(sys.argv[1]).resolve()
    wheels = Path(sys.argv[2])
    venv.EnvBuilder(with_pip=False, symlinks=True).create(directory)
    packages = directory / 'lib' / f'python{sys.version_info.major}.{sys.version_info.minor}' / 'site-packages'
    wheel, = wheels.glob('meson-*.whl')
    with zipfile.ZipFile(wheel) as archive:
        archive.extractall(packages)
    meson = directory / 'bin' / 'meson'
    meson.write_text(f'#!{directory}/bin/python3\nfrom mesonbuild.mesonmain import main\nimport sys\nsys.exit(main())\n')
    meson.chmod(0o755)


if __name__ == '__main__':
    main()
