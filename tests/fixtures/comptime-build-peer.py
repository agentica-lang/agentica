"""Peer of tests/fixtures/vm/comptime-build.agc: the same decoding of rows into fields, field by field, stopping at the
first Int that does not parse."""

USER = [("name", str), ("age", int), ("admin", bool)]
POINT = [("x", int), ("y", int)]


def decode(fields, row):
    values = {}
    for name, kind in fields:
        text = row.get(name, "")
        if kind is int:
            try:
                values[name] = int(text)
            except ValueError:
                return None
        elif kind is bool:
            values[name] = text == "true"
        else:
            values[name] = text
    return values


def show_user(row):
    user = decode(USER, row)
    if user is None:
        return "error"
    return "user %s %d %s" % (user["name"], user["age"], "true" if user["admin"] else "false")


def show_point(row):
    point = decode(POINT, row)
    return "error" if point is None else "point %d" % (point["x"] + point["y"])


def traced(row):
    total = 0
    for name in ("a", "b", "c"):
        print("read %s" % name)
        try:
            total += int(row.get(name, ""))
        except ValueError:
            return "error"
    return "triple %d" % total


print(show_user({"name": "Ana", "age": "41", "admin": "true"}))
print(show_user({"name": "Bo", "age": "7"}))
print(show_point({"x": "2", "y": "40"}))
print(show_point({"x": "2", "y": "z"}))
print(show_point({"x": "q", "y": "z"}))
print(traced({"a": "1", "b": "2", "c": "3"}))
print(traced({"a": "1", "b": "x", "c": "3"}))
