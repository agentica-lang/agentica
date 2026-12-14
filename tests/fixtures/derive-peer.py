"""Peer of tests/fixtures/vm/derive.agc: std/derive's to_map, from_map and key, written apart."""

USER = [("name", "str"), ("age", "int"), ("score", "float"), ("admin", "bool"), ("nick", "str?"), ("rank", "int?")]
PAIR = [("left", "str"), ("right", "str")]


def text(value):
    if isinstance(value, bool):
        return "true" if value else "false"
    return repr(value) if isinstance(value, float) else str(value)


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
        try:
            return int(raw)
        except ValueError:
            raise ValueError('the field %s: cannot convert "%s" to Int' % (name, raw))
    if kind.startswith("float"):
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


ANN = {"name": "ann", "age": 41, "score": 1.5, "admin": True, "nick": "an", "rank": None}
BO = {"name": "ñandú|x", "age": -3, "score": -0.0, "admin": False, "nick": None, "rank": 7}
ROWS = [
    {"name": "c", "age": "2", "score": "0.25", "admin": "false", "extra": "x"},
    {"age": "2", "score": "0.25", "admin": "false"},
    {"name": "c", "age": "two", "score": "0.25", "admin": "false"},
    {"name": "c", "age": "2", "score": "0.25", "admin": "yes"},
    {"name": "c", "age": "2", "score": "0.25", "admin": "true", "rank": "x"},
]
lines = [show(to_map(USER, ANN)), show(to_map(USER, BO)), key(USER, ANN), key(USER, BO),
         decoded(USER, to_map(USER, ANN)), decoded(USER, to_map(USER, BO))]
lines += [decoded(USER, row) for row in ROWS]
lines += [key(PAIR, {"left": left, "right": right})
          for left, right in (("a|b", "c"), ("a", "b|c"), ("1:a", ""), ("", "1:a"))]
print("\n".join(lines))
