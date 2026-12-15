// Peer of tests/fixtures/vm/derive.agc: std/derive's to_map, from_map and key, written apart, with Agentica's rules
// for the text of a number.
const USER = [["name", "str"], ["age", "int"], ["score", "float"], ["admin", "bool"], ["nick", "str?"], ["rank", "int?"],
  ["ratio", "float?"], ["flag", "bool?"]];
const PAIR = [["left", "str"], ["right", "str"]];
const INT = /^[+-]?[0-9]+$/;
const FLOAT = /^[+-]?[0-9]+(\.[0-9]+)?([eE][+-]?[0-9]+)?$/;

// Float#to_s: the shortest digits, positional unless scientific is shorter past 16 characters or below 1e-4.
function floatText(value) {
  const sign = Object.is(value, -0) || value < 0 ? "-" : "";
  if (value === 0) return `${sign}0.0`;
  const [mantissa, exponent] = Math.abs(value).toExponential().split("e");
  const digits = mantissa.replace(".", "").replace(/0+$/, "");
  const n = digits.length;
  const e = Number(exponent);
  const positional = n > e + 1 ? n + 1 : e + 3;
  const scientific = n + (n > 1 ? 1 : 0) + 2 + String(Math.abs(e)).length;
  if (e < -4 || (e >= 0 && positional > 16 && positional > scientific)) {
    return `${sign}${digits[0]}${n > 1 ? "." + digits.slice(1) : ""}e${e < 0 ? "-" : "+"}${Math.abs(e)}`;
  }
  if (e < 0) return `${sign}0.${"0".repeat(-e - 1)}${digits}`;
  const whole = e + 1;
  if (n > whole) return `${sign}${digits.slice(0, whole)}.${digits.slice(whole)}`;
  return `${sign}${digits}${"0".repeat(whole - n)}.0`;
}

function text(value, kind) {
  if (typeof value === "boolean") return value ? "true" : "false";
  if (kind.startsWith("float")) return floatText(value);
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
    if (!INT.test(raw)) throw new Error(`the field ${name}: cannot convert "${raw}" to Int`);
    return Number(raw);
  }
  if (kind.startsWith("float")) {
    if (!FLOAT.test(raw)) throw new Error(`the field ${name}: cannot convert "${raw}" to Float`);
    return Number(raw);
  }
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
const ann = { name: "ann", age: 41, score: 1.5, admin: true, nick: "an", rank: null, ratio: 1e16, flag: null };
const bo = { name: "ñandú|x", age: -3, score: -0, admin: false, nick: null, rank: 7, ratio: null, flag: false };
const rows = [
  [["name", "c"], ["age", "2"], ["score", "0.25"], ["admin", "false"], ["extra", "x"]],
  [["age", "2"], ["score", "0.25"], ["admin", "false"]],
  [["name", "c"], ["age", "two"], ["score", "0.25"], ["admin", "false"]],
  [["name", "c"], ["age", "2"], ["score", "0.25"], ["admin", "yes"]],
  [["name", "c"], ["age", "2"], ["score", "0.25"], ["admin", "true"], ["rank", "x"]],
  [["name", "c"], ["age", "2"], ["score", "x"], ["admin", "true"]],
  [["name", "c"], ["age", "2"], ["score", "1e+16"], ["admin", "true"], ["ratio", "x"]],
  [["name", "c"], ["age", "2"], ["score", "0.25"], ["admin", "true"], ["ratio", "-2.5e-7"], ["flag", "maybe"]],
  [["name", "c"], ["age", "+2"], ["score", "1E3"], ["admin", "true"], ["ratio", "123456789012345.0"], ["flag", "true"]],
];
const lines = [show(toMap(USER, ann)), show(toMap(USER, bo)), key(USER, ann), key(USER, bo),
  decoded(USER, toMap(USER, ann)), decoded(USER, toMap(USER, bo))];
for (const row of rows) lines.push(decoded(USER, row));
for (const [left, right] of [["a|b", "c"], ["a", "b|c"], ["1:a", ""], ["", "1:a"]]) lines.push(key(PAIR, { left, right }));
console.log(lines.join("\n"));
