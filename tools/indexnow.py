#!/usr/bin/env python3
"""
Tell Bing, Yandex and friends that the site changed.

GitHub Pages has no server to ping, so without this a new URL waits for a
crawler to wander past. IndexNow pushes it instead.

  python tools/indexnow.py              # every URL in docs/sitemap.xml
  python tools/indexnow.py --dry-run    # show what would be sent
  python tools/indexnow.py <url> [...]  # only the URLs you name

Google does not use IndexNow. Submit the sitemap in Search Console for that.
"""

import argparse
import json
import pathlib
import re
import sys
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parent.parent
DOCS = ROOT / "docs"
ENDPOINT = "https://api.indexnow.org/indexnow"

KEY_FILE = next(p for p in sorted(DOCS.glob("*.txt"))
                if re.fullmatch(r"[0-9a-f]{8,128}", p.stem))
KEY = KEY_FILE.read_text(encoding="utf-8").strip()

HOST = "a-obd.in"
KEY_LOCATION = f"https://{HOST}/{KEY_FILE.name}"


def sitemap_urls():
    xml = (DOCS / "sitemap.xml").read_text(encoding="utf-8")
    return re.findall(r"<loc>\s*([^<\s]+)\s*</loc>", xml)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("urls", nargs="*")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    urls = args.urls or sitemap_urls()
    if not urls:
        sys.exit("no URLs to submit")

    payload = {
        "host": HOST,
        "key": KEY,
        "keyLocation": KEY_LOCATION,
        "urlList": urls,
    }

    print(f"key file: {KEY_FILE.name}  ({len(urls)} URLs)")
    if args.dry_run:
        print(json.dumps(payload, indent=2))
        return

    body = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        ENDPOINT, data=body, method="POST",
        headers={"Content-Type": "application/json; charset=utf-8"},
    )
    with urllib.request.urlopen(req, timeout=30) as r:
        print("HTTP", r.status, "-", {200: "accepted", 202: "accepted, key pending"}.get(r.status, ""))

    for u in urls:
        print("  ", u)


if __name__ == "__main__":
    main()
