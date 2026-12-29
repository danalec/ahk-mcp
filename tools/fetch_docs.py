#!/usr/bin/env python3
"""Fetch the AutoHotkey documentation corpus at runtime into gitignored oracles/docs/.

Licensing: the documentation CONTENT is derived from AutoHotkey (GPL-2.0). This
repo is AGPL-3.0-only and bundles zero AHK content, so the corpus is fetched at
runtime into gitignored oracles/docs/ and NEVER committed or bundled. The source
JSON is published in the MIT-licensed truecrimedev/ahk-mcp repository; this script
only converts its format. Verify the content license before any redistribution.

Usage:
  python tools/fetch_docs.py                      # download from the default URL
  python tools/fetch_docs.py --from-local <json>  # convert a local copy (offline)
  python tools/fetch_docs.py --out <path>         # custom destination
"""
import argparse
import json
import os
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_URL = ("https://raw.githubusercontent.com/truecrimedev/ahk-mcp/master/"
               "data/ahk_documentation_full.json")
KINDS = {
    "BuiltInVariables": "Variable",
    "Functions": "Function",
    "Classes": "Class",
    "Module": "Function",
    "Directives": "Directive",
    "FlowControls": "FlowControl",
    "Operators": "Operator",
}


def convert(doc):
    # Normalize the source categories into flat entries. Names may embed a
    # signature (e.g. "MsgBox(Text, Title, Options)"); split the bare identifier
    # from the signature. Dedup by (name, kind), preferring entries that carry a
    # description (the Functions category) over the sparse Module index.
    best = {}
    for cat, items in doc.get("data", {}).items():
        kind = KINDS.get(cat, cat)
        if not isinstance(items, list):
            continue
        for it in items:
            raw = it.get("Name", "") or ""
            if not raw:
                continue
            bare = raw.split("(", 1)[0].strip()
            if not bare:
                continue
            k = "Directive" if (cat == "Module" and bare.startswith("#")) else kind
            params = it.get("Parameters", "") or ""
            sig = raw if "(" in raw else (bare + params if params else "")
            desc = it.get("Description", "") or ""
            path = it.get("Path", "") or ""
            url = ("https://www.autohotkey.com/docs/v2/" + path) if path else ""
            entry = {"name": bare, "kind": k, "description": desc,
                     "signature": sig, "url": url, "dialect": "v2"}
            key = (bare, k)
            if key not in best or (not best[key]["description"] and desc):
                best[key] = entry
    return {
        "version": "1.0",
        "source": "AutoHotkey v2 documentation (runtime-fetched; not bundled)",
        "entries": list(best.values()),
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--from-local", help="convert a local TrueCrime-format JSON instead of downloading")
    ap.add_argument("--url", default=DEFAULT_URL)
    ap.add_argument("--out", default=os.path.join(ROOT, "oracles", "docs", "ahk_docs.json"))
    a = ap.parse_args()
    if a.from_local:
        with open(a.from_local, encoding="utf-8") as f:
            raw = f.read()
    else:
        print("fetching", a.url)
        raw = urllib.request.urlopen(a.url, timeout=60).read().decode("utf-8")
    out = convert(json.loads(raw))
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    with open(a.out, "w", encoding="utf-8") as f:
        json.dump(out, f, ensure_ascii=False, indent=1)
    print("wrote", a.out, "| entries:", len(out["entries"]))


if __name__ == "__main__":
    main()
