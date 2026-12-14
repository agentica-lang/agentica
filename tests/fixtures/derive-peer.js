// Peer of tests/fixtures/vm/derive.agc: std/derive's to_map, from_map and key, written apart.
const USER = [["name", "str"], ["age", "int"], ["score", "float"], ["admin", "bool"], ["nick", "str?"], ["rank", "int?"]];
const PAIR = [["left", "str"], ["right", "str"]];

function text(value, kind) {
  if (typeof value === "boolean") return value ? "true" : "false";
  if (kind.startsWith("float")) {
    if (Object.is(value, -0)) return "-0.0";
    return Number.isInteger(value) ? value.toFixed(1) : String(value);
  }
  return String(value);
}

function toMap(fields, value) {
  const out = [];
  for (const [name, kind] of fields) if (value[name] !== null) out.push([name, text(value[name], kind)]);
  return out;
}

function key(fields, value) {
  let out = "";
  for (const [name, kind] of fields) {
    const found = value[name];
    if (found === null) {
      out += "~";
      continue;
    }
    const shown = text(kind.startsWith("float") ? found + 0 : found, kind);
    out += `${[...shown].length}:${shown}`;
  }
  return out;
}

function parse(name, kind, raw) {
  if (kind.startsWith("int")) {
    if (!/^-?[0-9]+$/.test(raw)) throw new Error(`the field ${name}: cannot convert "${raw}" to Int`);
    return Number(raw);
  }
  if (kind.startsWith("float")) return Number(raw);
  if (kind.startsWith("bool")) {
    if (raw === "true" || raw === "false") return raw === "true";
    throw new Error(`the field ${name}: cannot convert "${raw}" to Bool`);
  }
  return raw;
}

function decoded(fields, row) {
  const map = new Map(row);
  const value = {};
  try {
    for (const [name, kind] of fields) {
      if (!map.has(name)) {
        if (kind.endsWith("?")) {
          value[name] = null;
          continue;
        }
        throw new Error(`the field ${name} is missing`);
      }
      value[name] = parse(name, kind, map.get(name));
    }
  } catch (problem) {
    return `error: ${problem.message}`;
  }
  return `ok: ${key(fields, value)}`;
}

const show = (row) => row.map(([name, value]) => `${name}=${value}`).join(";");
const ann = { name: "ann", age: 41, score: 1.5, admin: true, nick: "an", rank: null };
const bo = { name: "ñandú|x", age: -3, score: -0, admin: false, nick: null, rank: 7 };
const rows = [
  [["name", "c"], ["age", "2"], ["score", "0.25"], ["admin", "false"], ["extra", "x"]],
  [["age", "2"], ["score", "0.25"], ["admin", "false"]],
  [["name", "c"], ["age", "two"], ["score", "0.25"], ["admin", "false"]],
  [["name", "c"], ["age", "2"], ["score", "0.25"], ["admin", "yes"]],
  [["name", "c"], ["age", "2"], ["score", "0.25"], ["admin", "true"], ["rank", "x"]],
];
const lines = [show(toMap(USER, ann)), show(toMap(USER, bo)), key(USER, ann), key(USER, bo),
  decoded(USER, toMap(USER, ann)), decoded(USER, toMap(USER, bo))];
for (const row of rows) lines.push(decoded(USER, row));
for (const [left, right] of [["a|b", "c"], ["a", "b|c"], ["1:a", ""], ["", "1:a"]]) lines.push(key(PAIR, { left, right }));
console.log(lines.join("\n"));
