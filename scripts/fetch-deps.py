#!/usr/bin/env python3
"""Download and unpack every upstream source listed in deps/manifest.toml.

Usage
  python3 scripts/fetch-deps.py                 # fetch everything missing
  python3 scripts/fetch-deps.py --only glib,gtk3
  python3 scripts/fetch-deps.py --force         # re-download and re-extract
  python3 scripts/fetch-deps.py --list          # print the manifest table
  python3 scripts/fetch-deps.py --verify        # only check cached archives

Layout
  deps/cache/<file>      downloaded archives (kept, so re-runs are offline)
  deps/src/<name>/       extracted source tree
  deps/src/<name>.patch  single-file downloads (kind = "patch")

Downloads resume with HTTP range requests, fall back to the mirror URL on
failure, and are rejected unless their SHA-256 matches the manifest.

The script only needs the Python standard library (3.8+), so it runs before
any build dependency is installed.
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.error
import urllib.request
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MANIFEST = os.path.join(ROOT, "deps", "manifest.toml")
CACHE = os.path.join(ROOT, "deps", "cache")
SRC = os.path.join(ROOT, "deps", "src")

CHUNK = 1 << 20
RETRIES = 3


# --------------------------------------------------------------------------
# manifest parsing
# --------------------------------------------------------------------------
# The manifest only uses a small TOML subset: [[dep]] tables whose values are
# single-line basic strings.  Parsing it here avoids depending on tomllib
# (Python 3.11+) or tomli.
def parse_manifest(path):
    deps = []
    current = None
    with open(path, encoding="utf-8") as fh:
        for lineno, raw in enumerate(fh, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if line == "[[dep]]":
                current = {}
                deps.append(current)
                continue
            if current is None:
                raise SystemExit(f"{path}:{lineno}: value outside [[dep]]")
            if "=" not in line:
                raise SystemExit(f"{path}:{lineno}: expected key = value")
            key, _, value = line.partition("=")
            key = key.strip()
            value = value.strip()
            if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
                value = value[1:-1]
            current[key] = value

    required = ("name", "version", "kind", "file", "url", "sha256", "license")
    for dep in deps:
        for key in required:
            if not dep.get(key):
                raise SystemExit(
                    f"{path}: dep {dep.get('name', '?')} is missing '{key}'"
                )
        if dep["kind"] not in ("tar", "zip", "patch"):
            raise SystemExit(
                f"{path}: dep {dep['name']} has unknown kind '{dep['kind']}'"
            )
        dep.setdefault("mirror", "")
        dep.setdefault("top", "")
    return deps


# --------------------------------------------------------------------------
# download
# --------------------------------------------------------------------------
def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(CHUNK), b""):
            digest.update(block)
    return digest.hexdigest()


def human(n):
    for unit in ("B", "KiB", "MiB", "GiB"):
        if n < 1024 or unit == "GiB":
            return f"{n:.1f} {unit}" if unit != "B" else f"{n} B"
        n /= 1024.0


def download_once(url, dest, resume):
    """Fetch url into dest.  Returns True on success."""
    have = os.path.getsize(dest) if resume and os.path.exists(dest) else 0
    req = urllib.request.Request(url, headers={"User-Agent": "firefox-ohos-fetch"})
    if have:
        req.add_header("Range", f"bytes={have}-")
    try:
        resp = urllib.request.urlopen(req, timeout=60)
    except urllib.error.HTTPError as exc:
        if exc.code == 416 and have:
            # already complete
            return True
        print(f"    HTTP {exc.code} for {url}")
        return False
    except Exception as exc:  # noqa: BLE001 - network errors are all retryable
        print(f"    {type(exc).__name__}: {exc}")
        return False

    total = resp.headers.get("Content-Length")
    total = int(total) + have if total else 0
    mode = "ab" if have and resp.status == 206 else "wb"
    if mode == "wb":
        have = 0

    done = have
    last = 0.0
    with open(dest, mode) as fh:
        while True:
            block = resp.read(CHUNK)
            if not block:
                break
            fh.write(block)
            done += len(block)
            now = time.time()
            if now - last > 2:
                last = now
                if total:
                    pct = 100.0 * done / total
                    sys.stdout.write(
                        f"\r    {human(done)} / {human(total)} ({pct:5.1f}%)"
                    )
                else:
                    sys.stdout.write(f"\r    {human(done)}")
                sys.stdout.flush()
    if total:
        sys.stdout.write("\n")
    return True


def fetch_archive(dep, force):
    dest = os.path.join(CACHE, dep["file"])
    os.makedirs(CACHE, exist_ok=True)

    if not force and os.path.exists(dest):
        if sha256_of(dest) == dep["sha256"]:
            print(f"  cached  {dep['file']}")
            return dest
        print(f"  cached archive has the wrong checksum, downloading again")
        os.remove(dest)

    urls = [u for u in (dep["url"], dep["mirror"]) if u]
    for url in urls:
        for attempt in range(1, RETRIES + 1):
            print(f"  get     {dep['file']}  <-  {url}"
                  + (f"  (attempt {attempt})" if attempt > 1 else ""))
            if not download_once(url, dest, resume=True):
                continue
            actual = sha256_of(dest)
            if actual == dep["sha256"]:
                print(f"  ok      {dep['file']}  sha256 verified")
                return dest
            print(f"    checksum mismatch: {actual}")
            os.remove(dest)
            break
    raise SystemExit(f"error: could not download {dep['name']} from {urls}")


# --------------------------------------------------------------------------
# extraction
# --------------------------------------------------------------------------
def strip_one(name):
    """Drop the first path component of an archive member name."""
    parts = name.split("/", 1)
    return parts[1] if len(parts) > 1 else ""


def is_zip(archive):
    """Sniff the container format instead of trusting the file extension.

    Mirrors sometimes serve a different container than the primary URL, so a
    download saved as .tar.gz may actually be a zip or a .tar.xz.
    """
    with open(archive, "rb") as fh:
        head = fh.read(4)
    return head[:2] == b"PK"


def extract(dep, archive):
    target = os.path.join(SRC, dep["name"])
    if os.path.exists(target):
        shutil.rmtree(target)
    os.makedirs(target)

    if dep["kind"] == "zip" or is_zip(archive):
        with zipfile.ZipFile(archive) as zf:
            for info in zf.infolist():
                rel = strip_one(info.filename)
                if not rel or rel.endswith("/"):
                    continue
                out = os.path.join(target, rel)
                os.makedirs(os.path.dirname(out), exist_ok=True)
                with zf.open(info) as src, open(out, "wb") as dst:
                    shutil.copyfileobj(src, dst)
                mode = (info.external_attr >> 16) & 0o777
                if mode:
                    os.chmod(out, mode)
        return target

    with tarfile.open(archive, "r:*") as tf:
        for member in tf:
            rel = strip_one(member.name)
            if not rel:
                continue
            member.name = rel
            if member.isdir():
                os.makedirs(os.path.join(target, rel), exist_ok=True)
                continue
            if not (member.isfile() or member.issym() or member.islnk()):
                continue
            tf.extract(member, target, set_attrs=True)
    return target


def fetch_patch(dep, archive):
    dest = os.path.join(SRC, dep["name"] + ".patch")
    shutil.copyfile(archive, dest)
    return dest


def is_done(dep):
    if dep["kind"] == "patch":
        return os.path.exists(os.path.join(SRC, dep["name"] + ".patch"))
    path = os.path.join(SRC, dep["name"])
    return os.path.isdir(path) and os.listdir(path)


# --------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--only", default="", help="comma separated dep names")
    ap.add_argument("--force", action="store_true",
                    help="re-download and re-extract even if present")
    ap.add_argument("--list", action="store_true", help="print the manifest")
    ap.add_argument("--verify", action="store_true",
                    help="only verify cached archives")
    args = ap.parse_args()

    deps = parse_manifest(MANIFEST)

    if args.list:
        width = max(len(d["name"]) for d in deps)
        for d in deps:
            print(f"{d['name']:<{width}}  {d['version']:<18} {d['license']}")
        return 0

    wanted = [n.strip() for n in args.only.split(",") if n.strip()]
    if wanted:
        unknown = set(wanted) - {d["name"] for d in deps}
        if unknown:
            raise SystemExit(f"error: unknown dep(s): {', '.join(sorted(unknown))}")
        deps = [d for d in deps if d["name"] in wanted]

    if args.verify:
        bad = 0
        for dep in deps:
            dest = os.path.join(CACHE, dep["file"])
            if not os.path.exists(dest):
                print(f"  missing {dep['file']}")
                bad += 1
            elif sha256_of(dest) != dep["sha256"]:
                print(f"  bad     {dep['file']}")
                bad += 1
            else:
                print(f"  ok      {dep['file']}")
        return 1 if bad else 0

    print(f"manifest: {os.path.relpath(MANIFEST, ROOT)}  ({len(deps)} entries)")
    failed = []
    for dep in deps:
        print(f"[{dep['name']} {dep['version']}]")
        if not args.force and is_done(dep):
            print(f"  present {os.path.relpath(os.path.join(SRC, dep['name']), ROOT)}")
            continue
        try:
            archive = fetch_archive(dep, args.force)
            if dep["kind"] == "patch":
                out = fetch_patch(dep, archive)
            else:
                out = extract(dep, archive)
            print(f"  unpacked {os.path.relpath(out, ROOT)}")
        except SystemExit:
            raise
        except Exception as exc:  # noqa: BLE001
            print(f"  FAILED: {type(exc).__name__}: {exc}")
            failed.append(dep["name"])

    if failed:
        print(f"\nerror: failed deps: {', '.join(failed)}", file=sys.stderr)
        return 1

    print("\nall sources ready under deps/src/")
    return 0


if __name__ == "__main__":
    sys.exit(main())
