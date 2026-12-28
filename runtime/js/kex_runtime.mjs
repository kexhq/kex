// The runtime of the programs `kex --emit-js` writes: plain JavaScript, for a
// browser and for Node, with its types in JSDoc.
//
// How a Kex value is kept:
//   Integer            a number, or a BigInt where a number is not exact
//   String             a string
//   Bool               true, false
//   None, an atom, a constructor without fields, ()    an interned Atom
//   a record, a constructor with fields                a Tagged
//   a tuple            an array
//   a list             Cons cells, ended by `nil`
//   a function         a function
//
// A line `// intrinsic name/arity` says that the function below it answers
// that intrinsic; the compiler reads them, and refuses a program that needs
// another.

/** @typedef {number | bigint | string | boolean | Atom | Tagged | Cons | Value[] | Function} Value */

export class Atom {
  /** @param {string} name */
  constructor(name) {
    this.name = name;
  }
}

export class Tagged {
  /** @param {string} tag @param {Value[]} fields */
  constructor(tag, fields) {
    this.tag = tag;
    this.fields = fields;
  }
}

export class Cons {
  /** @param {Value} head @param {Value} tail */
  constructor(head, tail) {
    this.head = head;
    this.tail = tail;
  }
}

/** @type {Map<string, Atom>} */
const atoms = new Map();

/** @param {string} name @returns {Atom} */
export function atom(name) {
  let found = atoms.get(name);
  if (found === undefined) {
    found = new Atom(name);
    atoms.set(name, found);
  }
  return found;
}

export const nil = atom("[]");
export const emptyMap = atom("#{}");
const unit = atom("Kex.Unit");

// ── Failures ────────────────────────────────────────────────────────────────

/** What ends a program: `die`, or a failure of its own. */
export class KexError extends Error {}

/** @param {string} message @returns {never} */
export function fail(message) {
  throw new KexError(message);
}

/** @returns {never} */
export function noClause() {
  return fail("no matching clause");
}

// intrinsic value.error/1
/** @param {Value} message @returns {never} */
export function value_error(message) {
  return fail(show(message));
}

// ── Shapes ──────────────────────────────────────────────────────────────────

/** @param {Value} value @param {string} tag @param {number} count */
export const isTagged = (value, tag, count) =>
  value instanceof Tagged && value.tag === tag && value.fields.length === count;

/** @param {Value} value @param {number} count */
export const isTuple = (value, count) => Array.isArray(value) && value.length === count;

/** @param {Value} value */
export const isCons = (value) => value instanceof Cons;

/** The field at `position`; a record's first is at 2. */
export function field(value, position) {
  if (value instanceof Tagged) return value.fields[position - 2];
  if (Array.isArray(value)) return value[position - 1];
  return fail("not a record");
}

/** @param {Value} callee @param {Value[]} args */
export function apply(callee, ...args) {
  if (typeof callee !== "function") return fail("not a function");
  if (callee.length !== args.length) return fail("a function called with another number of arguments");
  return callee(...args);
}

// ── Integers ────────────────────────────────────────────────────────────────

const isInteger = (value) => typeof value === "number" || typeof value === "bigint";

/** A BigInt as a number again where that is exact: equal Integers look alike. */
export function normal(big) {
  const small = Number(big);
  return Number.isSafeInteger(small) ? small : big;
}

function operands(a, b) {
  if (!isInteger(a) || !isInteger(b)) fail("only Integers can be calculated with yet");
}

export function add(a, b) {
  if (typeof a === "number" && typeof b === "number") {
    const sum = a + b;
    if (Number.isSafeInteger(sum)) return sum;
  }
  operands(a, b);
  return normal(BigInt(a) + BigInt(b));
}

export function sub(a, b) {
  if (typeof a === "number" && typeof b === "number") {
    const difference = a - b;
    if (Number.isSafeInteger(difference)) return difference;
  }
  operands(a, b);
  return normal(BigInt(a) - BigInt(b));
}

export function mul(a, b) {
  if (typeof a === "number" && typeof b === "number") {
    // `+ 0`: 0 * -1 is -0, which no Integer is.
    const product = a * b + 0;
    if (Number.isSafeInteger(product)) return product;
  }
  operands(a, b);
  return normal(BigInt(a) * BigInt(b));
}

export const neg = (a) => sub(0, a);

export function quot(a, b) {
  operands(a, b);
  if (b === 0) return fail("division by zero");
  if (typeof a === "number" && typeof b === "number") return Math.trunc(a / b) + 0;
  return normal(BigInt(a) / BigInt(b));
}

export function rem(a, b) {
  operands(a, b);
  if (b === 0) return fail("division by zero");
  if (typeof a === "number" && typeof b === "number") return (a % b) + 0;
  return normal(BigInt(a) % BigInt(b));
}

// ── Comparing ───────────────────────────────────────────────────────────────

export function equal(a, b) {
  for (;;) {
    if (a === b) return true;
    if (a instanceof Cons && b instanceof Cons) {
      if (!equal(a.head, b.head)) return false;
      a = a.tail;
      b = b.tail;
      continue;
    }
    if (a instanceof Tagged && b instanceof Tagged) {
      return a.tag === b.tag && equal(a.fields, b.fields);
    }
    if (Array.isArray(a) && Array.isArray(b)) {
      return a.length === b.length && a.every((element, i) => equal(element, b[i]));
    }
    return false;
  }
}

export const unequal = (a, b) => !equal(a, b);

function ordered(a, b) {
  if (!isInteger(a) || !isInteger(b)) fail("only Integers can be ordered yet");
}

export function less(a, b) {
  ordered(a, b);
  return a < b;
}

export const greater = (a, b) => less(b, a);
export const atMost = (a, b) => !less(b, a);
export const atLeast = (a, b) => !less(a, b);
export const not = (a) => a === false;

// intrinsic type.integer/1
export const type_integer = isInteger;

// intrinsic type.number/1
export const type_number = isInteger; // there are no Floats yet

// intrinsic type.float/1
export const type_float = () => false;

// intrinsic type.binary/1
export const type_binary = (value) => typeof value === "string";

// intrinsic type.boolean/1
export const type_boolean = (value) => typeof value === "boolean";

// intrinsic type.atom/1
export const type_atom = (value) =>
  typeof value === "boolean" || (value instanceof Atom && value !== nil && value !== emptyMap);

// intrinsic type.list/1
export const type_list = (value) => value instanceof Cons || value === nil;

// intrinsic type.tuple/1
export const type_tuple = (value) => value instanceof Tagged || Array.isArray(value);

// intrinsic type.map/1
export const type_map = (value) => value === emptyMap;

// intrinsic value.is_record/3
/** Whether it has the tag, and as many parts with it. */
export const value_is_record = (value, tag, size) =>
  value instanceof Tagged && atom(value.tag) === tag && value.fields.length + 1 === size;

// intrinsic value.tuple_size/1
export const value_tuple_size = (value) =>
  value instanceof Tagged ? value.fields.length + 1 : value.length;

// intrinsic number.equal/2
export const number_equal = (a, b) => equal(a, b);

// intrinsic integer.text/1
export const integer_text = (value) => String(value);

// ── Text ────────────────────────────────────────────────────────────────────

/** @param {Value} value @returns {string} */
export function show(value) {
  if (typeof value === "string") return value;
  if (isInteger(value) || typeof value === "boolean") return String(value);
  if (value === unit) return "()";
  if (value === atom("None")) return "";
  return fail("a value of this type cannot be shown yet");
}

export const join = (...parts) => parts.join("");

// intrinsic kex.show/1
export const kex_show = show;
// intrinsic prelude.showValue/1
export const prelude_showValue = show;

// intrinsic kex.kind/1
/** What sort of value it is, as an atom. @param {Value} value */
export function kex_kind(value) {
  if (isInteger(value)) return atom("integer");
  if (typeof value === "boolean") return atom("bool");
  if (typeof value === "string") return atom("string");
  if (isCons(value) || value === nil) return atom("list");
  if (value === atom("None")) return atom("none");
  if (value === unit) return atom("other");
  if (value === emptyMap) return atom("map");
  if (value instanceof Atom) return atom("atom");
  if (value instanceof Tagged) return atom(value.tag === "Range" ? "other" : "tuple");
  return atom(Array.isArray(value) ? "tuple" : "other");
}

// ── Ranges ──────────────────────────────────────────────────────────────────

// intrinsic range.make/2
export const range_make = (first, last) => new Tagged("Range", [first, last]);

// intrinsic range.bounds/1
export const range_bounds = (range) => [range.fields[0], range.fields[1]];

// intrinsic range.step/1
export const range_step = (range) => (range.fields.length === 3 ? range.fields[2] : 1);

// intrinsic range.items/1
/** @returns {Value} */
export function range_items(range) {
  const [first, last] = range_bounds(range);
  const step = range_step(range);
  if (!isInteger(first) || !isInteger(last)) return fail("only a range of Integers can be walked yet");
  const items = [];
  for (let at = first; step > 0 ? at <= last : at >= last; at = add(at, step)) items.push(at);
  return items.reduceRight((rest, item) => new Cons(item, rest), nil);
}

// ── For any type ────────────────────────────────────────────────────────────
//
// Library functions that find the one for the type of their argument, and so
// reach every type there is. These serve the types there are here, and fail for
// the rest.

/** Whether its type may say itself what is equal. @param {Value} value */
const ownEquality = (value) =>
  value instanceof Tagged || value instanceof Cons || Array.isArray(value) ||
  (value instanceof Atom && /^[A-Z]/.test(value.name) && value !== atom("None") && value !== unit);

// intrinsic prelude.==/2
export function prelude___(a, b) {
  if (ownEquality(a) || ownEquality(b)) return fail("values of this type cannot be compared yet");
  return equal(a, b);
}

// intrinsic number.eq/2
export const number_eq = prelude___;

// intrinsic prelude.items/1
export function prelude_items(value) {
  if (isTagged(value, "Range", 2) || isTagged(value, "Range", 3)) return range_items(value);
  return fail("the items of a value of this type cannot be listed yet");
}

// intrinsic prelude.to/Showable/3
export function prelude_to_Showable(value, type, _shows) {
  if (isInteger(value) && type instanceof Tagged && type.fields[0] === "String") {
    return new Tagged("Just", [String(value)]);
  }
  return fail("a value of this type cannot be converted yet");
}

// intrinsic io.inspect_plain/1
export function io_inspect_plain(value) {
  if (typeof value === "string") return fail("a String cannot be shown as written yet");
  return show(value);
}

// intrinsic fun.patternMismatch/2
export const fun_patternMismatch = (where, value) =>
  fail(`${where}runtime error: pattern mismatch — got ${io_inspect_plain(value)}`);

// ── Input and output ────────────────────────────────────────────────────────

let pending = "";
let writeLine = (line) => console.log(line);

/** Where printed lines go, `console.log` at first: a page may show them. */
export function setOutput(write) {
  writeLine = write;
}

function write(text) {
  const lines = (pending + text).split("\n");
  pending = lines.pop();
  for (const line of lines) writeLine(line);
}

// intrinsic io.printLine/1
export function io_printLine(text) {
  write(show(text) + "\n");
  return unit;
}

// intrinsic io.print/1
export function io_print(text) {
  write(show(text));
  return unit;
}

/** Runs a program's `main`. */
export function start(main) {
  try {
    main();
  } finally {
    if (pending !== "") {
      writeLine(pending);
      pending = "";
    }
  }
}
