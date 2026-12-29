"""Files are valid JSON without duplicate keys (jsonfilter on the camera would take the first of them)."""
import json
import sys


def pairs(items):
    seen = {}
    for k, v in items:
        if k in seen:
            raise ValueError(f"повторный ключ {k!r}")
        seen[k] = v
    return seen


for path in sys.argv[1:]:
    text = open(path, encoding="utf-8").read()
    try:
        json.loads(text, object_pairs_hook=pairs)
    except ValueError as e:
        at = getattr(e, "pos", None)
        near = "" if at is None else f", около: {text[max(0, at - 60):at + 20]!r}"
        sys.exit(f"{path}: {e}{near}")
