#!/bin/bash
# scripts/pyfix-inject.sh — make _sqlite3 importable inside mach's virtualenvs
#
# mach requires Python 3.10+, and on many hosts the only 3.10 build was
# compiled without the _sqlite3 extension.  glean and diskcache import sqlite3
# while mach starts, so the build aborts with ModuleNotFoundError.
#
# Three approaches that do not work:
#   1. MACH_USE_SYSTEM_PYTHON=1 — deprecated, raises a traceback immediately;
#   2. PYTHONPATH — moz.build re-executes python for the virtualenv and strips
#      PYTHONPATH to keep host site-packages out of the build;
#   3. dropping the .so into the virtualenv's site-packages — mach.pth removes
#      that directory from sys.path and keeps only an allow-list.
#
# What does work: write a pyext.pth into every virtualenv's site-packages that
# points at host-python/pyext/ in this repository.  pyext.pth sorts after
# mach.pth, so the path it adds survives.  The extension itself is a
# self-contained build of sqlite 3.31.1 with no system library dependencies.
#
# Called from env.sh (covers existing virtualenvs) and again by
# scripts/build-firefox.sh after ./mach configure, because the first mach run
# creates the virtualenv and the initial injection would have nothing to write.
set -u
_HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FF_OHOS_ROOT="${FF_OHOS_ROOT:-$(cd "${_HERE}/.." && pwd)}"
PYEXT_DIR="${FF_OHOS_ROOT}/host-python/pyext"
PYFIX_NAME="_sqlite3.cpython-310-x86_64-linux-gnu.so"

[ -f "${PYEXT_DIR}/${PYFIX_NAME}" ] || {
    echo "[pyfix] warning: ${PYEXT_DIR}/${PYFIX_NAME} missing, skipping" >&2
    exit 0
}

for _sp in "${HOME}"/.mozbuild/srcdirs/*/_virtualenvs/*/lib/python3.10/site-packages; do
    [ -d "${_sp}" ] || continue
    printf '%s\n' "${PYEXT_DIR}" > "${_sp}/pyext.pth" 2>/dev/null \
        || echo "[pyfix] warning: cannot write ${_sp}/pyext.pth" >&2
done
unset _sp PYEXT_DIR PYFIX_NAME _HERE
