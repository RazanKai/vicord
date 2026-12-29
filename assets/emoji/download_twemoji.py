#!/usr/bin/env python3
"""Fetch the bundled Twemoji 72x72 PNGs listed in `index.tsv` (next to this script).

`index.tsv` is the maintained emoji list and picker order:
    <emoji sequence>\t<file key>
where the key is the normalized lowercase hex codepoints joined by '-' with every U+FE0F
removed, which is also the local PNG basename. The PNGs come from jdecked/twemoji v17.0.3
(72x72, graphics CC-BY 4.0, code/Unicode data MIT); the licence texts live in
mods/vicord/licenses/ and ship in the package under LICENSES/twemoji/. Upstream Twemoji
filenames keep some U+FE0F segments (e.g. `1f469-200d-2764-fe0f-200d-1f469`), so the
fetcher derives the upstream candidate names from the sequence (including U+FE0F) plus the
normalized `key.png` / `key-fe0f.png` variants. The full set is committed, so the script is
idempotent: existing PNGs are skipped unless --force, and `--check` verifies every index
key has a PNG without using the network.

Usage: python3 assets/emoji/download_twemoji.py [--limit N] [--force] [--check]
"""
import argparse
import os
import sys
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
INDEX = os.path.join(HERE, "index.tsv")
BASE_URL = "https://cdn.jsdelivr.net/gh/jdecked/twemoji@17.0.3/assets/72x72/"


def read_index():
    if not os.path.exists(INDEX):
        sys.stderr.write(
            "error: %s is missing.\n"
            "index.tsv is the maintained emoji list (sequence<TAB>key, in picker order); restore it\n"
            "from the repository (or generate it from the Twemoji upstream list) and re-run.\n" % INDEX
        )
        sys.exit(2)
    rows = []
    seen = set()
    with open(INDEX, encoding="utf-8") as f:
        for lineno, line in enumerate(f, 1):
            line = line.rstrip("\n")
            if not line.strip():
                continue
            parts = line.split("\t")
            if len(parts) != 2 or not parts[0] or not parts[1]:
                sys.stderr.write("error: %s:%d: expected <sequence>\\t<key>\n" % (INDEX, lineno))
                sys.exit(2)
            seq, key = parts
            if key in seen:
                sys.stderr.write("error: %s:%d: duplicate key %s\n" % (INDEX, lineno, key))
                sys.exit(2)
            seen.add(key)
            rows.append((seq, key))
    if not rows:
        sys.stderr.write("error: %s has no emoji entries\n" % INDEX)
        sys.exit(2)
    return rows


def upstream_names(seq, key):
    """Candidate Twemoji 72x72 basenames (with .png) for a normalized index row."""
    names = []

    def add(name):
        if name not in names:
            names.append(name)

    # Twemoji keeps FE0F segments inside ZWJ sequence filenames (e.g. ...-2640-fe0f);
    # the row's sequence carries the proper FE0F positions, while `key` is normalized.
    if "\u200d" in seq:
        add("-".join("%x" % ord(ch) for ch in seq))
    add(key)
    if "-" in key:
        add(key + "-fe0f")
    return [name + ".png" for name in names]


def fetch(seq, key):
    for name in upstream_names(seq, key):
        url = BASE_URL + name
        for attempt in range(3):
            try:
                req = urllib.request.Request(url, headers={"User-Agent": "vicord-assets/0.1"})
                with urllib.request.urlopen(req, timeout=20) as resp:
                    data = resp.read()
                if data[:8] == b"\x89PNG\r\n\x1a\n":
                    return data
                break
            except Exception as exc:  # noqa: BLE001
                if getattr(exc, "code", None) == 404:
                    break
                if attempt == 2:
                    sys.stderr.write("  %s: %s\n" % (key, exc))
                time.sleep(0.3 * (attempt + 1))
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--limit", type=int, default=0, help="only process the first N entries")
    ap.add_argument("--force", action="store_true", help="re-download existing PNGs")
    ap.add_argument("--check", action="store_true", help="verify files exist; no network")
    args = ap.parse_args()

    rows = read_index()
    if args.limit > 0:
        rows = rows[: args.limit]

    if args.check:
        missing = [key for _, key in rows if not os.path.exists(os.path.join(HERE, key + ".png"))]
        if missing:
            sys.stderr.write(
                "error: %d of %d emoji PNGs are missing (first: %s)\n"
                % (len(missing), len(rows), ", ".join(missing[:8]))
            )
            return 1
        print("emoji assets ok: %d entries in index.tsv, all PNGs present" % len(rows))
        return 0

    os.makedirs(HERE, exist_ok=True)
    downloaded = 0
    kept = 0
    failed = []
    for i, (seq, key) in enumerate(rows):
        path = os.path.join(HERE, key + ".png")
        if os.path.exists(path) and not args.force:
            kept += 1
            continue
        data = fetch(seq, key)
        if data is None:
            failed.append(key)
            continue
        with open(path, "wb") as out:
            out.write(data)
        downloaded += 1
        if (i + 1) % 100 == 0:
            print("  %d/%d..." % (i + 1, len(rows)), file=sys.stderr)

    print(
        "twemoji: %d entries, %d downloaded, %d already present, %d failed"
        % (len(rows), downloaded, kept, len(failed))
    )
    if failed:
        sys.stderr.write("error: could not download: %s\n" % ", ".join(failed[:20]))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
