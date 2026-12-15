"""Peer of tests/fixtures/vm/derive.agc: std/derive's to_map, from_map and key, written apart, with Agentica's rules
for the text of a number."""
import re
import sys
from decimal import Decimal

USER = [("name", "str"), ("age", "int"), ("score", "float"), ("admin", "bool"), ("nick", "str?"), ("rank", "int?"),
        ("ratio", "float?"), ("flag", "bool?")]
PAIR = [("left", "str"), ("right", "str")]
INT = re.compile(r"[+-]?[0-9]+")
FLOAT = re.compile(r"[+-]?[0-9]+(\.[0-9]+)?([eE][+-]?[0-9]+)?")


def float_text(value):
    """Float#to_s: the shortest digits, positional unless scientific is shorter past 16 characters or below 1e-4."""
    sign = "-" if str(value).startswith("-") else ""
    if value == 0:
        return sign + "0.0"
    found = Decimal(repr(abs(value)))
    digits = "".join(map(str, found.as_tuple().digits)).rstrip("0")
    n, e = len(digits), found.adjusted()
    positional = n + 1 if n > e + 1 else e + 3
    scientific = n + (n > 1) + 2 + len(str(abs(e)))
    if e < -4 or (e >= 0 and positional > 16 and positional > scientific):
        mantissa = digits[0] + ("." + digits[1:] if n > 1 else "")
        return "%s%se%s%d" % (sign, mantissa, "-" if e < 0 else "+", abs(e))
    if e < 0:
        return sign + "0." + "0" * (-e - 1) + digits
    whole = e + 1
    if n > whole:
        return sign + digits[:whole] + "." + digits[whole:]
    return sign + digits + "0" * (whole - n) + ".0"


def text(value):
    if isinstance(value, bool):
        return "true" if value else "false"
    return float_text(value) if isinstance(value, float) else str(value)


def to_map(fields, value):
    return {name: text(value[name]) for name, _ in fields if value[name] is not None}


def key(fields, value):
    out = ""
    for name, _ in fields:
        found = value[name]
        if found is None:
            out += "~"
        else:
            shown = text(found + 0.0 if isinstance(found, float) else found)
            out += "%d:%s" % (len(shown), shown)
    return out


def parse(name, kind, raw):
    if kind.startswith("int"):
        if not INT.fullmatch(raw):
            raise ValueError('the field %s: cannot convert "%s" to Int' % (name, raw))
        return int(raw)
    if kind.startswith("float"):
        if not FLOAT.fullmatch(raw):
            raise ValueError('the field %s: cannot convert "%s" to Float' % (name, raw))
        return float(raw)
    if kind.startswith("bool"):
        if raw in ("true", "false"):
            return raw == "true"
        raise ValueError('the field %s: cannot convert "%s" to Bool' % (name, raw))
    return raw


def decoded(fields, row):
    value = {}
    try:
        for name, kind in fields:
            if name not in row:
                if kind.endswith("?"):
                    value[name] = None
                    continue
                raise ValueError("the field %s is missing" % name)
            value[name] = parse(name, kind, row[name])
    except ValueError as problem:
        return "error: %s" % problem
    return "ok: " + key(fields, value)


def show(row):
    return ";".join("%s=%s" % pair for pair in row.items())


ANN = {"name": "ann", "age": 41, "score": 1.5, "admin": True, "nick": "an", "rank": None, "ratio": 1.0e16,
       "flag": None}
BO = {"name": "ñandú|x", "age": -3, "score": -0.0, "admin": False, "nick": None, "rank": 7, "ratio": None,
      "flag": False}
ROWS = [
    {"name": "c", "age": "2", "score": "0.25", "admin": "false", "extra": "x"},
    {"age": "2", "score": "0.25", "admin": "false"},
    {"name": "c", "age": "two", "score": "0.25", "admin": "false"},
    {"name": "c", "age": "2", "score": "0.25", "admin": "yes"},
    {"name": "c", "age": "2", "score": "0.25", "admin": "true", "rank": "x"},
    {"name": "c", "age": "2", "score": "x", "admin": "true"},
    {"name": "c", "age": "2", "score": "1e+16", "admin": "true", "ratio": "x"},
    {"name": "c", "age": "2", "score": "0.25", "admin": "true", "ratio": "-2.5e-7", "flag": "maybe"},
    {"name": "c", "age": "+2", "score": "1E3", "admin": "true", "ratio": "123456789012345.0", "flag": "true"},
]
lines = [show(to_map(USER, ANN)), show(to_map(USER, BO)), key(USER, ANN), key(USER, BO),
         decoded(USER, to_map(USER, ANN)), decoded(USER, to_map(USER, BO))]
lines += [decoded(USER, row) for row in ROWS]
lines += [key(PAIR, {"left": left, "right": right})
          for left, right in (("a|b", "c"), ("a", "b|c"), ("1:a", ""), ("", "1:a"))]
sys.stdout.reconfigure(encoding="utf-8", newline="\n")
print("\n".join(lines))
