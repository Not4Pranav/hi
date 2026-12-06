#!/usr/bin/env python3
"""Fetch the shared libraries Chrome needs into a private prefix, without root.

The cloud VM has no package lists and no root, so `apt-get install` cannot run.
This resolves the requested packages (plus their Depends, recursively) from the
Ubuntu archive's Packages index, downloads the debs and extracts them into
/tmp/r2wlibs/root. Set LD_LIBRARY_PATH to its lib dirs before launching Chrome.

`R2W_LIBS=/path` puts the prefix elsewhere (test/tools/chrome-env.sh passes it
through so a second setup can be tried without disturbing the first).

A completion marker `.r2w-ready` under the prefix indicates that the base
library closure has been fully extracted.  If marker is missing the fetch is
retried; if extraction fails for any requested package, the marker is not written
and the next source will retry as well.
"""

import gzip
import os
import subprocess
import sys
import urllib.parse
import urllib.request

SERIES = "noble"
ARCH = "amd64"
BASE = "http://archive.ubuntu.com/ubuntu"
PREFIX = os.path.join(os.environ.get("R2W_LIBS", "/tmp/r2wlibs"), "root")
DEBS = "/tmp/debs"

# Index of all Ubuntu packages for the series and arch, covering main/universe
# and updates+security.
CDN = [f"dists/{SERIES}", f"dists/{SERIES}-updates", f"dists/{SERIES}-security"]
COMPS = ["main", "universe"]


def fetch(url):
    req = urllib.request.Request(url, headers={"User-Agent": "r2w-libs/1"})
    return urllib.request.urlopen(req, timeout=60).read()


def load_index():
    pkgs = {}
    for dist in CDN:
        for comp in COMPS:
            url = f"{BASE}/{dist}/{comp}/binary-{ARCH}/Packages.gz"
            try:
                raw = gzip.decompress(fetch(url)).decode("utf-8", "replace")
            except Exception as exc:  # noqa: BLE001
                print(f"index {dist}/{comp}: {exc}", file=sys.stderr)
                continue
            for block in raw.split("\n\n"):
                name = version = filename = None
                depends = ""
                for line in block.splitlines():
                    if line.startswith("Package: "):
                        name = line[9:].strip()
                    elif line.startswith("Version: "):
                        version = line[9:].strip()
                    elif line.startswith("Filename: "):
                        filename = line[10:].strip()
                    elif line.startswith("Depends: "):
                        depends = line[9:].strip()
                if not name or not filename:
                    continue
                rec = {"version": version, "filename": filename, "depends": depends}
                # later indices (updates/security) supersede the release ones
                pkgs[name] = rec
    return pkgs


def dep_names(depends):
    names = []
    for group in depends.split(","):
        group = group.strip()
        if not group:
            continue
        alt = group.split("|")[0].strip()
        name = alt.split(" ")[0]
        if ":" in name:  # multiarch qualifier
            name = name.split(":")[0]
        names.append(name)
    return names


def main():
    os.makedirs(DEBS, exist_ok=True)
    os.makedirs(PREFIX, exist_ok=True)

    pkgs = load_index()
    print(f"index: {len(pkgs)} packages")

    WANT = [
        "libnss3", "libnspr4", "libatk1.0-0t64", "libatk-bridge2.0-0t64",
        "libatspi2.0-0t64", "libcups2t64", "libcairo2", "libpango-1.0-0",
        "libxkbcommon0", "libxcomposite1", "libxdamage1", "libxfixes3",
        "libxrandr2", "libasound2t64", "libgbm1", "libdrm2",
    ]

    todo, seen = list(WANT) + sys.argv[1:], set()
    failed = []

    while todo:
        name = todo.pop()
        if name in seen:
            continue
        seen.add(name)
        rec = pkgs.get(name)
        if not rec:
            print(f"missing from index: {name}", file=sys.stderr)
            continue

        dest = os.path.join(DEBS, os.path.basename(rec["filename"]))
        # Extract before renaming, so only a .deb known to unpack becomes the
        # cache entry: a truncated download or corrupt leftover never sticks.
        fresh = not os.path.exists(dest)
        deb = dest + ".part" if fresh else dest
        if fresh:
            data = fetch(f"{BASE}/{urllib.parse.quote(rec['filename'], safe='/._+-~')}")
            with open(deb, "wb") as fh:
                fh.write(data)

        res = subprocess.run(["dpkg-deb", "-x", deb, PREFIX], check=False)
        if res.returncode != 0:
            failed.append(name)
            # Drop the bad file so the next run fetches instead of reusing it.
            try:
                os.remove(deb)
            except FileNotFoundError:
                pass
            print(
                f"extract failed for {name} ({os.path.basename(dest)}); "
                "continuing with other packages",
                file=sys.stderr,
            )
        elif fresh:
            os.replace(deb, dest)

        # resolve this package's dependencies recursively
        todo.extend(dep_names(rec["depends"]))

    marker = os.path.join(PREFIX, ".r2w-ready")
    if failed:
        # Do not leave a stale "ready" marker over a prefix this run could not
        # complete; the next source will retry the fetch.
        try:
            os.remove(marker)
        except FileNotFoundError:
            pass
        print(
            f"{len(failed)} packages failed to extract: "
            " ".join(failed),
            file=sys.stderr,
        )
        print("prefix is incomplete; rerun to retry", file=sys.stderr)
        return 1

    with open(marker, "w") as fh:
        fh.write("ok\n")
    print(f"extracted {len(seen)} packages into {PREFIX}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
