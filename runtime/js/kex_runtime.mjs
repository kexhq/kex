// The runtime of the programs `kex --emit-js` writes: plain JavaScript, for a
// browser and for Node, with its types in JSDoc.
//
// How a Kex value is kept:
//   Integer            a number, or a BigInt where a number is not exact
//   Float              a Float, always finite; where the emitted code knows that
//                      it has one, a bare number
//   String             a string
//   Char               a Tagged of its code point, one for each
//   Bool               true, false
//   None, an atom, a constructor without fields, ()    an interned Atom
//   a record, a constructor with fields                a Tagged
//   a tuple            an array
//   a list             Cons cells, ended by `nil`
//   a map              a tree of MapNodes, ended by `emptyMap`
//   a function         a function
//
// A line `// intrinsic name/arity` says that the function below it implements
// that intrinsic; the compiler reads them, and refuses a program that needs
// another.

/** @typedef {number | bigint | Float | string | boolean | Atom | Tagged | Cons | MapNode | Value[] | Function} Value */

export class Atom {
  /** @param {string} name */
  constructor(name) {
    this.name = name;
  }
}

export class Float {
  /** @param {number} value */
  constructor(value) {
    this.value = value;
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

/** An entry of a map, with those before it on its left and those after on its right. */
class MapNode {
  /** @param {Value} key @param {Value} value @param {MapNode | Atom} left @param {MapNode | Atom} right */
  constructor(key, value, left, right) {
    this.key = key;
    this.value = value;
    this.left = left;
    this.right = right;
    this.size = sizeOf(left) + sizeOf(right) + 1;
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
const voidValue = atom("Kex.Unit");

/** @type {Map<number, Tagged>} */
const chars = new Map();

/** The Char of a code point, always the same one. @param {number} codePoint @returns {Tagged} */
export function char(codePoint) {
  let found = chars.get(codePoint);
  if (found === undefined) {
    found = new Tagged("Char", [codePoint]);
    chars.set(codePoint, found);
  }
  return found;
}

// ── Failures ────────────────────────────────────────────────────────────────

/** What ends a program: `die`, or a failure of its own. */
export class KexError extends Error {}

/** What `.try` leaves a body with, where a `rescue` or its function takes it. */
export class TryFailure extends Error {
  /** @param {Value} value */
  constructor(value) {
    super();
    this.value = value;
  }
}

/** What a `rescue` is given, or a function that `.try` leaves (`tryOnly`); the rest goes on. */
export function rescued(caught, tryOnly, outer) {
  if (caught instanceof RangeError && caught.message.includes("call stack")) {
    caught = new KexError("runtime error: stack overflow: recursion too deep");
  }
  if (!(caught instanceof TryFailure) && (tryOnly || !(caught instanceof KexError))) throw caught;
  place = outer;
  return caught instanceof TryFailure ? caught.value : caught.message;
}

/** Where the program called the library function it is in, or "". */
let place = "";

export const placeNow = () => place;

/** What a `return` in a block leaves the function with that the block is written in. */
class Returned {
  constructor(call, value) {
    this.call = call;
    this.value = value;
  }
}

// intrinsic return.scope/1
/** Calls a function's whole body, with what a `return` in one of its blocks names this call by. */
export function return_scope(body) {
  const call = { isOver: false, process: running };
  const outer = place;
  try {
    return apply(body, call);
  } catch (caught) {
    return returnedTo(call, caught, outer);
  } finally {
    call.isOver = true;
  }
}

// blocks return.scope/1
export function* return_scope$waiting(body) {
  const call = { isOver: false, process: running };
  const outer = place;
  try {
    return yield* apply$waiting(body, call);
  } catch (caught) {
    return returnedTo(call, caught, outer);
  } finally {
    call.isOver = true;
  }
}

function returnedTo(call, caught, outer) {
  if (!(caught instanceof Returned) || caught.call !== call) throw caught;
  place = outer;
  return caught.value;
}

// intrinsic return.leave/2
/** Goes back to `call`, or gives the value where that is over or another process's. */
export function return_leave(call, value) {
  if (call.isOver || call.process !== running) return value;
  throw new Returned(call, value);
}

// intrinsic value.enter/1
/** Before a call of a library function at `site`: where the one around it was called. */
export function value_enter(site) {
  const outer = place;
  place = site;
  return outer;
}

// intrinsic value.leave/2
/** After it, with what it gave. */
export function value_leave(outer, result) {
  place = outer;
  return result;
}

/**
 * Ends the program with a message, which names the place the program called the
 * library at unless it names one.
 * @param {string} message @returns {never}
 */
export function fail(message) {
  if (place === "" || message.startsWith("assertion failed") || /^.*?:\d+:\d+: runtime error: /.test(message)) {
    throw new KexError(message);
  }
  throw new KexError(`${place}: runtime error: ${message.replace(/^runtime error: /, "")}`);
}

/**
 * What an operation written at `site` ("file:line:column: ") ends a program
 * with, as on BEAM.
 * @param {string} site @param {string} message @returns {never}
 */
const failAt = (site, message) => fail(`${site}runtime error: ${message}`);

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

/** @param {Value} value */
export const isMap = (value) => value instanceof MapNode || value === emptyMap;

/** @param {Value} value */
export const isInteger = (value) => typeof value === "number" || typeof value === "bigint";

/** @param {Value} value */
export const isFloat = (value) => value instanceof Float;

/** @param {Value} value */
export const isNumber = (value) => isInteger(value) || isFloat(value);

/** A Bool is an atom too. @param {Value} value */
export const isAtom = (value) =>
  typeof value === "boolean" || (value instanceof Atom && value !== nil && value !== emptyMap);

/** @param {Value} value */
export const isList = (value) => value instanceof Cons || value === nil;

/** A record and a variant with fields are tuples too. @param {Value} value */
export const isAnyTuple = (value) => value instanceof Tagged || Array.isArray(value);

/** @param {Value} value @param {number} count */
export const takesArguments = (value, count) =>
  typeof value === "function" && value.length === count;

/** @param {Value} value */
const isChar = (value) => value instanceof Tagged && value.tag === "Char";

/** A Char's text. @param {Tagged} value @returns {string} */
const charText = (value) => String.fromCodePoint(value.fields[0]);

/** The tag is counted. @param {Tagged | Value[]} value */
export const tupleSize = (value) =>
  value instanceof Tagged ? value.fields.length + 1 : value.length;

/** What is at `position`: a tag at 1 and the first field at 2. */
export function field(value, position) {
  if (value instanceof Tagged) return position === 1 ? atom(value.tag) : value.fields[position - 2];
  if (Array.isArray(value)) return value[position - 1];
  return fail("not a record");
}

/**
 * Calls a function value, which need not take as many arguments as it is given:
 * one of several parameters takes a tuple of as many apart, or waits for the
 * rest; one of none ignores them; and what it gives takes those too many.
 * @param {Value} callee @param {Value[]} args
 */
export function apply(callee, ...args) {
  if (typeof callee !== "function") return fail("not a function");
  if (isWaiting(callee)) return fail("this block waits for a message or a time, which it cannot do here yet");
  const takes = callee.length;
  if (takes === args.length) return callee(...args);
  if (args.length === 1 && isTuple(args[0], takes)) return callee(...args[0]);
  if (args.length < takes) {
    const rest = (...more) => callee(...args, ...more);
    return Object.defineProperty(rest, "length", { value: takes - args.length });
  }
  const result = callee(...args.slice(0, takes));
  return takes === 0 && typeof result !== "function" ? result : apply(result, ...args.slice(takes));
}

const WaitingBlock = Object.getPrototypeOf(function* () {}).constructor;

/**
 * Whether a function value waits for a message or a time. Such a one is a
 * generator, as is each function that may call one: it stops where it waits, and
 * `run` goes on with it later. What ends in `$waiting` does as the function of the
 * name before it, for blocks that may wait.
 */
const isWaiting = (callee) => callee instanceof WaitingBlock;

/** Calls it as it is, and waits where it does. */
function* called(callee, ...args) {
  const result = callee(...args);
  return isWaiting(callee) ? yield* result : result;
}

/** `apply`, of a function value that may wait. */
export function* apply$waiting(callee, ...args) {
  if (typeof callee !== "function") return fail("not a function");
  if (!isWaiting(callee)) return apply(callee, ...args);
  const takes = callee.length;
  if (takes === args.length) return yield* callee(...args);
  if (args.length === 1 && isTuple(args[0], takes)) return yield* callee(...args[0]);
  if (args.length < takes) {
    const rest = function* (...more) { return yield* callee(...args, ...more); };
    return Object.defineProperty(rest, "length", { value: takes - args.length });
  }
  const result = yield* callee(...args.slice(0, takes));
  return takes === 0 && typeof result !== "function" ? result : yield* apply$waiting(result, ...args.slice(takes));
}

// blocks fun.threadStates/3
export function* fun_threadStates$waiting(blocks, initial, statement) {
  let state = initial;
  const steps = elementsOf(blocks).map((block) => {
    const step = function* (...args) {
      const [value, next] = yield* called(block, ...args, state);
      state = next;
      return value;
    };
    return Object.defineProperty(step, "length", { value: block.length - 1 });
  });
  const value = yield* called(statement, ...steps);
  return [value, state];
}

// blocks fun.threadState/3
export const fun_threadState$waiting = (block, initial, statement) =>
  fun_threadStates$waiting(listOf([block]), initial, statement);

// intrinsic fun.threadStates/3
/**
 * Runs a statement whose blocks reassign variables around it: each takes the
 * variables' values after its arguments, and gives its result with the new ones.
 */
export function fun_threadStates(blocks, initial, statement) {
  let state = initial;
  const steps = elementsOf(blocks).map((block) => {
    const step = (...args) => {
      const [value, next] = block(...args, state);
      state = next;
      return value;
    };
    return Object.defineProperty(step, "length", { value: block.length - 1 });
  });
  const value = statement(...steps);
  return [value, state];
}

// intrinsic fun.threadState/3
export const fun_threadState = (block, initial, statement) =>
  fun_threadStates(listOf([block]), initial, statement);

// ── Integers ────────────────────────────────────────────────────────────────

/** A BigInt as a number again where that is exact: equal Integers look alike. */
export function normal(big) {
  const small = Number(big);
  return Number.isSafeInteger(small) ? small : big;
}

/** A bare Float that is a whole number, as an Integer. */
const integerFrom = (whole) => (Number.isSafeInteger(whole) ? whole + 0 : normal(BigInt(whole)));

// ── Floats ──────────────────────────────────────────────────────────────────

/** The bare number of a Float. @param {Value} value @returns {number} */
export function floatValue(value) {
  if (value instanceof Float) return value.value;
  return fail("a value that is not a Float where one was to be");
}

const infinity = (negative) => (negative ? "-Infinity" : "Infinity");

/** Of bare Floats, as the functions down to `floatDivide` are. */
export function floatAdd(a, b, site) {
  const sum = a + b;
  if (Number.isFinite(sum)) return sum;
  const larger = Math.abs(a) >= Math.abs(b) ? a : b;
  return failAt(site, `Float addition: result overflowed (${infinity(larger < 0)})`);
}

export function floatSubtract(a, b, site) {
  const difference = a - b;
  if (Number.isFinite(difference)) return difference;
  const negative = Math.abs(a) >= Math.abs(b) ? a < 0 : b >= 0;
  return failAt(site, `Float subtraction: result overflowed (${infinity(negative)})`);
}

export function floatMultiply(a, b, site) {
  const product = a * b;
  if (Number.isFinite(product)) return product;
  return failAt(site, `Float multiplication: result overflowed (${infinity(a < 0 !== b < 0)})`);
}

export function floatDivide(a, b, site) {
  const quotient = a / b;
  if (Number.isFinite(quotient) && Number.isFinite(b)) return quotient;
  if (b === 0) return failAt(site, "division by zero");
  return failAt(site, `Float division: result overflowed (${infinity(a < 0 !== b < 0)})`);
}

/** As every backend writes a Float: `2.0`, `0.001`, `1.5e20`. */
function floatText(number) {
  if (number === 0) return Object.is(number, -0) ? "-0.0" : "0.0";
  const sign = number < 0 ? "-" : "";
  const size = Math.abs(number);
  // The fewest digits that are read back as it, and an exponent.
  const [digits, exponent] = size.toExponential().replace(".", "").split("e");
  if (size < 1e-4 || size >= 1e16) {
    return `${sign}${digits[0]}.${digits.slice(1) || "0"}e${Number(exponent)}`;
  }
  // How many digits come before the point.
  const whole = Number(exponent) + 1;
  if (whole <= 0) return `${sign}0.${"0".repeat(-whole)}${digits}`;
  return `${sign}${digits.slice(0, whole).padEnd(whole, "0")}.${digits.slice(whole) || "0"}`;
}

// ── Arithmetic ──────────────────────────────────────────────────────────────

/** A number as a bare Float; infinite for an Integer past them all. */
const nearestFloat = (value) => (value instanceof Float ? value.value : Number(value));

/** Of two numbers that are not both Integers. */
function floats(operation, a, b, site) {
  if (!isNumber(a) || !isNumber(b)) return fail("only numbers can be calculated with yet");
  return new Float(operation(nearestFloat(a), nearestFloat(b), site));
}

export function add(a, b, site) {
  if (typeof a === "number" && typeof b === "number") {
    const sum = a + b;
    if (Number.isSafeInteger(sum)) return sum;
  }
  if (!isInteger(a) || !isInteger(b)) return floats(floatAdd, a, b, site);
  return normal(BigInt(a) + BigInt(b));
}

export function sub(a, b, site) {
  if (typeof a === "number" && typeof b === "number") {
    const difference = a - b;
    if (Number.isSafeInteger(difference)) return difference;
  }
  if (!isInteger(a) || !isInteger(b)) return floats(floatSubtract, a, b, site);
  return normal(BigInt(a) - BigInt(b));
}

export function mul(a, b, site) {
  if (typeof a === "number" && typeof b === "number") {
    // `+ 0`: 0 * -1 is -0, which no Integer is.
    const product = a * b + 0;
    if (Number.isSafeInteger(product)) return product;
  }
  if (!isInteger(a) || !isInteger(b)) return floats(floatMultiply, a, b, site);
  return normal(BigInt(a) * BigInt(b));
}

/** Two Integers divide to one, rounded toward zero. */
export function div(a, b, site) {
  if (b === 0) return failAt(site, "division by zero");
  if (typeof a === "number" && typeof b === "number") return Math.trunc(a / b) + 0;
  if (!isInteger(a) || !isInteger(b)) return floats(floatDivide, a, b, site);
  return normal(BigInt(a) / BigInt(b));
}

export const neg = (a) => (a instanceof Float ? new Float(-a.value) : sub(0, a, ""));

export function rem(a, b) {
  if (!isInteger(a) || !isInteger(b)) return fail("only Integers have a remainder");
  if (b === 0) return fail("modulo by zero");
  if (typeof a === "number" && typeof b === "number") return (a % b) + 0;
  return normal(BigInt(a) % BigInt(b));
}

// intrinsic integer.modulo/2
/** With the sign of `b`, where `rem` has that of `a`. */
export const integer_modulo = (a, b) => rem(add(rem(a, b), b), b);

// ── Bits ────────────────────────────────────────────────────────────────────

const bits = (operation) => (a, b) => normal(operation(BigInt(a), BigInt(b)));

// intrinsic bits.and/2
export const bits_and = bits((a, b) => a & b);
// intrinsic bits.or/2
export const bits_or = bits((a, b) => a | b);
// intrinsic bits.xor/2
export const bits_xor = bits((a, b) => a ^ b);
// intrinsic bits.not/1
export const bits_not = (a) => sub(-1, a, "");

const shifted = (name, operation) => (number, by) =>
  by < 0 ? fail(`Bits.${name}: bit position cannot be negative`) : normal(operation(BigInt(number), BigInt(by)));

// intrinsic bits.shiftLeft/2
export const bits_shiftLeft = shifted("shiftLeft", (number, by) => number << by);
// intrinsic bits.shiftRight/2
export const bits_shiftRight = shifted("shiftRight", (number, by) => number >> by);

const isSet = shifted("test?", (number, at) => (number >> at) & 1n);

// intrinsic bits.test?/2
export const bits_test_ = (number, at) => isSet(number, at) === 1;
// intrinsic bits.set/2
export const bits_set = shifted("set", (number, at) => number | (1n << at));
// intrinsic bits.clear/2
export const bits_clear = shifted("clear", (number, at) => number & ~(1n << at));
// intrinsic bits.toggle/2
export const bits_toggle = shifted("toggle", (number, at) => number ^ (1n << at));

const inBinary = (name, number) =>
  number < 0 ? fail(`Bits.${name} is undefined for a negative Integer`) : number === 0 ? "" : number.toString(2);

// intrinsic bits.count/1
export const bits_count = (number) => inBinary("count", number).replaceAll("0", "").length;
// intrinsic bits.width/1
export const bits_width = (number) => inBinary("width", number).length;

// intrinsic number.pow/3
export function number_pow(a, b, site) {
  if (isInteger(a) && isInteger(b) && b >= 0) return normal(BigInt(a) ** BigInt(b));
  if (!isNumber(a) || !isNumber(b)) return fail("only numbers can be calculated with yet");
  const power = nearestFloat(a) ** nearestFloat(b);
  if (Number.isFinite(power)) return new Float(power);
  const negative = a < 0 && isInteger(b) && rem(b, 2) !== 0;
  return failAt(site, `exponentiation: result overflowed (${infinity(negative)})`);
}

/** The Float `number` that `Math.what` gives, unless there is none. */
function mathResult(what, number) {
  if (Number.isNaN(number)) return fail(`Math.${what}: undefined result (NaN)`);
  if (!Number.isFinite(number)) return fail(`Math.${what}: result overflowed (${infinity(number < 0)})`);
  return new Float(number);
}

/** A number `Math.what` is given, as a bare Float. */
function mathNumber(what, value) {
  const number = nearestFloat(value);
  return Number.isFinite(number) ? number : fail(`Math.${what}: the Integer is too large for a Float`);
}

const math = (what, operation, value) => mathResult(what, operation(mathNumber(what, value)));

// intrinsic number.sqrt/1
export function number_sqrt(value) {
  const number = nearestFloat(value);
  if (!Number.isFinite(number)) return fail("sqrt: the Integer is too large for a Float");
  return number < 0 ? fail("sqrt: undefined result (NaN)") : new Float(Math.sqrt(number));
}

// intrinsic math.sqrt/1
export const math_sqrt = (value) => math("sqrt", Math.sqrt, value);

// intrinsic math.sin/1
export const math_sin = (value) => math("sin", Math.sin, value);

// intrinsic math.cos/1
export const math_cos = (value) => math("cos", Math.cos, value);

// intrinsic math.tan/1
export const math_tan = (value) => math("tan", Math.tan, value);

// intrinsic math.asin/1
export const math_asin = (value) => math("asin", Math.asin, value);

// intrinsic math.acos/1
export const math_acos = (value) => math("acos", Math.acos, value);

// intrinsic math.atan/1
export const math_atan = (value) => math("atan", Math.atan, value);

// intrinsic math.sinh/1
export const math_sinh = (value) => math("sinh", Math.sinh, value);

// intrinsic math.cosh/1
export const math_cosh = (value) => math("cosh", Math.cosh, value);

// intrinsic math.tanh/1
export const math_tanh = (value) => math("tanh", Math.tanh, value);

// intrinsic math.exp/1
export const math_exp = (value) => math("exp", Math.exp, value);

/** A logarithm, which an Integer past the Floats has too. `base` is the natural one of its base. */
function logarithm(what, operation, base, value) {
  if (typeof value !== "bigint" || value < 0n || Number.isFinite(Number(value))) {
    return operation(mathNumber(what, value));
  }
  const shift = value.toString(2).length - 53;
  return (Math.log(Number(value >> BigInt(shift))) + shift * Math.LN2) / base;
}

// intrinsic math.log/1
export const math_log_1 = (value) => mathResult("log", logarithm("log", Math.log, 1, value));

// intrinsic math.log/2
export const math_log_2 = (value, base) =>
  mathResult("log", logarithm("log", Math.log, 1, value) / logarithm("log", Math.log, 1, base));

// intrinsic math.log2/1
export const math_log2 = (value) => mathResult("log2", logarithm("log2", Math.log2, Math.LN2, value));

// intrinsic math.log10/1
export const math_log10 = (value) => mathResult("log10", logarithm("log10", Math.log10, Math.LN10, value));

// intrinsic math.pow/2
export const math_pow = (a, b) => mathResult("pow", mathNumber("pow", a) ** mathNumber("pow", b));

// intrinsic math.atan2/2
export const math_atan2 = (y, x) => mathResult("atan2", Math.atan2(mathNumber("atan2", y), mathNumber("atan2", x)));

// intrinsic math.hypot/2
/** Scaled where the squares would leave the Floats and the result does not. */
export function math_hypot(x, y) {
  const a = Math.abs(mathNumber("hypot", x));
  const b = Math.abs(mathNumber("hypot", y));
  const large = Math.max(a, b);
  const small = Math.min(a, b);
  if (large === 0) return new Float(0);
  if (large < 1e150 && small > 1e-150) return new Float(Math.sqrt(a * a + b * b));
  return mathResult("hypot", large * Math.sqrt(1 + (small / large) ** 2));
}

// intrinsic math.cbrt/1
/** The whole root of a whole cube. */
export function math_cbrt(value) {
  const number = mathNumber("cbrt", value);
  const root = Math.abs(number) ** (1 / 3);
  const whole = Math.round(root);
  return new Float((number < 0 ? -1 : 1) * (whole ** 3 === Math.abs(number) ? whole : root));
}

// intrinsic float.formatFixed/2
/** A Float with so many decimals, a tie going away from zero. */
export function float_formatFixed(value, places) {
  if (!(value instanceof Float) || !isInteger(places) || places < 0 || places > 15) {
    return fail("decimal places must be between 0 and 15");
  }
  const size = Math.abs(value.value);
  const count = Number(places);
  const digits = size < 1e21 ? size.toFixed(count) : `${BigInt(size)}${count > 0 ? "." : ""}${"0".repeat(count)}`;
  return value.value < 0 && /[1-9]/.test(digits) ? `-${digits}` : digits;
}

// intrinsic number.floor/1
export const number_floor = (value) =>
  isInteger(value) ? value : integerFrom(Math.floor(floatValue(value)));

// intrinsic number.ceil/1
export const number_ceil = (value) =>
  isInteger(value) ? value : integerFrom(Math.ceil(floatValue(value)));

// intrinsic number.toInteger/1
export const number_toInteger = (value) =>
  isInteger(value) ? value : integerFrom(Math.trunc(floatValue(value)));

// intrinsic number.round/1
/** A half is rounded away from zero, where Math.round takes it up. */
export function number_round(value) {
  if (isInteger(value)) return value;
  const number = floatValue(value);
  const whole = Math.trunc(number);
  return integerFrom(Math.abs(number - whole) >= 0.5 ? whole + Math.sign(number) : whole);
}

// intrinsic number.abs/1
export function number_abs(value) {
  if (value instanceof Float) return new Float(Math.abs(value.value));
  return value < 0 ? neg(value) : value;
}

// intrinsic math.floor/1
export const math_floor = number_floor;

// intrinsic math.abs/1
export const math_abs = number_abs;

// ── Comparing ───────────────────────────────────────────────────────────────

/**
 * Whether two values are the same, by default as values of the same type;
 * with `byValue`, numbers are where they are equal: `1` and `1.0`.
 */
export function equal(a, b, byValue = false) {
  for (;;) {
    if (a === b) return true;
    if (byValue && isNumber(a) && isNumber(b)) return compare(a, b) === 0;
    // `0.0` is not `-0.0` here.
    if (a instanceof Float && b instanceof Float) return Object.is(a.value, b.value);
    if (a instanceof Cons && b instanceof Cons) {
      if (!equal(a.head, b.head, byValue)) return false;
      a = a.tail;
      b = b.tail;
      continue;
    }
    if (a instanceof MapNode && b instanceof MapNode) {
      return equal(map_entries(a), map_entries(b), byValue);
    }
    if (a instanceof Tagged && b instanceof Tagged) {
      return a.tag === b.tag && equal(a.fields, b.fields, byValue);
    }
    if (Array.isArray(a) && Array.isArray(b)) {
      return a.length === b.length && a.every((element, i) => equal(element, b[i], byValue));
    }
    return false;
  }
}

export const unequal = (a, b) => !equal(a, b);
export const sameNumber = (a, b) => equal(a, b, true);
export const otherNumber = (a, b) => !equal(a, b, true);

/**
 * Below zero where `a` comes first, zero where they are
 * the same. Numbers are compared exactly: JavaScript rounds no BigInt for it.
 */
function compare(a, b) {
  if (typeof a === "string" && typeof b === "string") return compareText(a, b);
  if (isChar(a) && isChar(b)) return a.fields[0] - b.fields[0];
  if (!isNumber(a) || !isNumber(b)) return order(a, b);
  const left = a instanceof Float ? a.value : a;
  const right = b instanceof Float ? b.value : b;
  return left < right ? -1 : left > right ? 1 : 0;
}

/** By code point, where JavaScript's `<` goes by UTF-16 unit. */
function compareText(a, b) {
  const shorter = Math.min(a.length, b.length);
  for (let i = 0; i < shorter; i++) {
    if (a.charCodeAt(i) !== b.charCodeAt(i)) return a.codePointAt(i) - b.codePointAt(i);
  }
  return a.length - b.length;
}

/** What two values' type says of their order: below zero, zero, above, or undefined. */
function ownOrder(a, b) {
  const own = shapeOf(a)?.compare;
  if (!own || shapeOf(b)?.compare !== own) return undefined;
  const order = own(a, b);
  if (order === atom("Less")) return -1;
  if (order === atom("Equal")) return 0;
  return order === atom("Greater") ? 1 : undefined;
}

/** `number` as a value of the type of `like`, where that is a `Numeric` one: `1` as `1/1`. */
function lifted(number, like) {
  const convert = isNumber(number) ? shapeOf(like)?.fromNumber : undefined;
  return convert ? convert(like, number) : number;
}

const noOrder = () => fail("values of these types cannot be compared yet");

/** Whether only the runtime of the library knows how to compare it. */
const isForeign = (value) =>
  value instanceof Tagged && value.tag !== "Range" && !isChar(value) && !isTagged(value, "Binary", 1) &&
  !results.has(value.tag) && !shapeOf(value);

/** An atom is before a value with fields, as Empty is before Node(1). */
const kindOrder = (value) => (isAtom(value) ? 1 : isAnyTuple(value) ? 2 : fail("values of these types have no order"));

/**
 * The order `sort`, `min` and `max` go by: a type's own `compare`, else by
 * what a value holds, in turn.
 * @param {Value} a @param {Value} b @returns {number}
 */
function order(a, b) {
  for (;;) {
    if (a === b) return 0;
    if ((isNumber(a) && isNumber(b)) || (typeof a === "string" && typeof b === "string") || (isChar(a) && isChar(b))) {
      return compare(a, b);
    }
    [a, b] = isNumber(a) ? [lifted(a, b), b] : [a, lifted(b, a)];
    const own = ownOrder(a, b);
    if (own !== undefined) return own;
    if (isForeign(a) || isForeign(b)) return noOrder();
    if (isList(a) && isList(b)) {
      if (a === nil || b === nil) return a === nil ? -1 : 1;
      const first = order(a.head, b.head);
      if (first !== 0) return first;
      a = a.tail;
      b = b.tail;
      continue;
    }
    const kinds = kindOrder(a) - kindOrder(b);
    if (kinds !== 0) return kinds;
    if (isAtom(a)) return compareText(atomText(a), atomText(b));
    if (tupleSize(a) !== tupleSize(b)) return tupleSize(a) - tupleSize(b);
    for (let i = 1; i <= tupleSize(a); i++) {
      const part = order(field(a, i), field(b, i));
      if (part !== 0) return part;
    }
    return 0;
  }
}

/** @param {Value} value */
const atomText = (value) => (value instanceof Atom ? value.name : String(value));

/**
 * Kex's `==`: numbers by value, a type with its own `compare` by that, and
 * the rest by what they hold.
 * @param {Value} a @param {Value} b @returns {boolean}
 */
function same(a, b) {
  for (;;) {
    if (a === b) return true;
    if (isNumber(a) && isNumber(b)) return compare(a, b) === 0;
    [a, b] = isNumber(a) ? [lifted(a, b), b] : [a, lifted(b, a)];
    const own = ownOrder(a, b);
    if (own !== undefined) return own === 0;
    if (isForeign(a) || isForeign(b)) return noOrder();
    if (a instanceof Cons && b instanceof Cons) {
      if (!same(a.head, b.head)) return false;
      a = a.tail;
      b = b.tail;
      continue;
    }
    if (a instanceof MapNode && b instanceof MapNode) {
      if (a.size !== b.size) return false;
      const others = entriesOf(b);
      return entriesOf(a).every(({ key, value }, i) => keyOrder(key, others[i].key) === 0 && same(value, others[i].value));
    }
    const left = a instanceof Tagged ? a.fields : a;
    const right = b instanceof Tagged ? b.fields : b;
    if (!Array.isArray(left) || !Array.isArray(right)) return false;
    return a.tag === b.tag && left.length === right.length && left.every((each, i) => same(each, right[i]));
  }
}

export const less = (a, b) =>
  typeof a === "number" && typeof b === "number" ? a < b : compare(a, b) < 0;
export const greater = (a, b) => less(b, a);
export const atMost = (a, b) => !less(b, a);
export const atLeast = (a, b) => !less(a, b);
export const not = (a) => a === false;

// intrinsic integer.text/1
export const integer_text = (value) => String(value);

// ── Text ────────────────────────────────────────────────────────────────────

/**
 * What the runtime knows of a record or a constructor: its type, its name, a
 * record's fields, and its type's own `showValue`, `compare` and `fromNumber`.
 * @typedef {{type: string, name: string, fields: string[] | null,
 *   show: ((value: Value) => string) | null,
 *   compare: ((a: Value, b: Value) => Value) | null,
 *   fromNumber: ((like: Value, number: Value) => Value) | null}} Shape
 */

/** By tag and number of fields. @type {Map<string, Shape>} */
const shapes = new Map();

/** Says how the values the program makes are written. */
export function setShapes(described) {
  for (const [tag, count, type, owner, name, fields, show, compare, fromNumber] of described) {
    shapes.set(`${tag}/${count}`, { type, owner, name, fields, show, compare, fromNumber });
  }
}

/** @param {Value} value @returns {Shape | undefined} */
function shapeOf(value) {
  if (value instanceof Atom) return shapes.get(`${value.name}/0`);
  return value instanceof Tagged ? shapes.get(`${value.tag}/${value.fields.length}`) : undefined;
}

const escapes = new Map([
  ["\\", "\\\\"], ["\n", "\\n"], ["\r", "\\r"], ["\t", "\\t"], ["\x1b", "\\e"], ["\0", "\\0"],
  ['"', '\\"'], ["'", "\\'"], ["${", "\\${"],
]);

/** Text with what `special` finds in it as a literal writes it. */
const escaped = (text, special) =>
  text.replace(special, (found) => escapes.get(found) ??
    `\\x${found.charCodeAt(0).toString(16).toUpperCase().padStart(2, "0")}`);

/** Text as a String literal writes it. @param {string} text */
const quoted = (text) => `"${escaped(text, /\$\{|["\\\x00-\x1f\x7f]/g)}"`;

/** An atom as it is written: `:name`, or `:"two words"`. @param {string} name */
const atomLiteral = (name) =>
  /^[\p{L}0-9_@]+$/u.test(name) && !name.endsWith("@") && !name.includes("@@")
    ? `:${name}` : `:${quoted(name)}`;

/** The constructors of the library that need no Shape. */
const results = new Set(["Just", "Ok", "Error"]);

/** The constructors of the library's Ordering, which the runtime makes. */
const orderings = new Set(["Less", "Equal", "Greater"]);

/** Whether a program could write it as an atom. @param {string} name */
const isAtomName = (name) => /^(?!\p{Lu})\p{L}/u.test(name);

const unknown = () => fail("a value of this type cannot be shown yet");

/** A map's key as a program writes it: an atom without the colon. @param {Value} key */
function inspectKey(key) {
  const shown = inspect(key);
  return shown.startsWith(":") ? shown.slice(1) : shown;
}

/** @param {Value[]} values */
const inspectAll = (values) => values.map(inspect).join(", ");

/**
 * A value as a program writes it: what `inspect` gives, and how one inside
 * another shows.
 * @param {Value} value @returns {string}
 */
export function inspect(value) {
  if (typeof value === "string") return quoted(value);
  if (value === atom("None")) return "None";
  if (value === nil) return "[]";
  if (value === emptyMap) return "{}";
  if (value === voidValue) return "()";
  if (isChar(value)) return `'${escaped(charText(value), /['\\\x00-\x1f\x7f]/g)}'`;
  if (value instanceof Cons) {
    const elements = [];
    for (let rest = value; rest instanceof Cons; rest = rest.tail) elements.push(rest.head);
    return `[${inspectAll(elements)}]`;
  }
  if (Array.isArray(value)) return `(${inspectAll(value)})`;
  if (value instanceof MapNode) {
    return `{ ${entriesOf(value).map((entry) => `${inspectKey(entry.key)}: ${inspect(entry.value)}`).join(", ")} }`;
  }
  if (typeof value === "function") return "<function>";
  const shape = shapeOf(value);
  if (value instanceof Atom) {
    if (shape) return shape.fields === null ? shape.name : `${shape.name} {}`;
    if (orderings.has(value.name)) return value.name;
    return isAtomName(value.name) ? atomLiteral(value.name) : unknown();
  }
  if (!(value instanceof Tagged)) return show(value);
  if (value.tag === "Range") {
    const [first, last] = value.fields;
    const range = `${inspect(first)}..${inspect(last)}`;
    return value.fields.length === 3 ? `(${range}).by(${show(value.fields[2])})` : range;
  }
  if (results.has(value.tag)) return `${value.tag}(${inspectAll(value.fields)})`;
  if (isTagged(value, "Rational.Rational", 2)) return `(${value.fields.map(show).join("/")})`;
  if (isTagged(value, "Complex.Complex", 2)) {
    const [real, imaginary] = value.fields.map(show);
    return `(${real}${imaginary.startsWith("-") ? "" : "+"}${imaginary}i)`;
  }  // Of a type that says nothing of its values, which only this runtime makes, or of none.
  if (!shape?.name) {
    if (isTagged(value, "Binary", 1)) return binary_render(value);
    if (value instanceof ProcessValue) return `#Process<${value.process.number}>`;
    if (isTagged(value, "Reference", 1)) return `#Reference<${value.fields[0]}>`;
    if (isTagged(value, "Sender", 1)) {
      const [process, number] = value.fields[0];
      return `Sender { pid: ${inspect(process)}, ref: #Reference<${number}> }`;
    }
    return shape ? `<${shape.type}>` : unknown();
  }
  if (shape.fields === null) return `${shape.name}(${inspectAll(value.fields)})`;
  const fields = shape.fields.map((name, i) => `${name}: ${inspect(value.fields[i])}`);
  return `${shape.name} { ${fields.join(", ")} }`;
}

/** A value's text, whatever its type says of it. @param {Value} value @returns {string} */
export function show(value) {
  if (typeof value === "string") return value;
  if (isInteger(value) || typeof value === "boolean") return String(value);
  if (value instanceof Float) return floatText(value.value);
  if (isChar(value)) return charText(value);
  return inspect(value);
}

export const join = (...parts) => parts.join("");

// intrinsic kex.show/1
export const kex_show = show;
// intrinsic prelude.showValue/1
/** A value's text for users, which its type may write itself. @param {Value} value @returns {string} */
export function prelude_showValue(value) {
  if (value === atom("None")) return "";
  if (isTagged(value, "Just", 1) || isTagged(value, "Ok", 1)) return prelude_showValue(value.fields[0]);
  const own = shapeOf(value)?.show;
  return own ? own(value) : show(value);
}

// intrinsic kex.kind/1
/** What sort of value it is, as an atom. @param {Value} value */
export function kex_kind(value) {
  if (isInteger(value)) return atom("integer");
  if (isFloat(value)) return atom("float");
  if (typeof value === "boolean") return atom("bool");
  if (typeof value === "string") return atom("string");
  if (isCons(value) || value === nil) return atom("list");
  if (value === atom("None")) return atom("none");
  if (value === voidValue) return atom("other");
  if (isMap(value)) return atom("map");
  if (value instanceof Atom) return atom("atom");
  if (isChar(value)) return atom("char");
  if (value instanceof Tagged) return atom(value.tag === "Range" || value.tag === "Binary" ? "other" : "tuple");
  return atom(Array.isArray(value) ? "tuple" : "other");
}

// ── Ranges ──────────────────────────────────────────────────────────────────

// intrinsic range.make/2
export const range_make = (first, last) => new Tagged("Range", [first, last]);

/** Whether a range between them has steps, which one of Floats does not. */
const isStepped = (first, last) =>
  (isInteger(first) && isInteger(last)) || (isChar(first) && isChar(last));

/** What a range counts with: an Integer, or a Char's code point. */
const placeOf = (value) => (isChar(value) ? value.fields[0] : value);

// intrinsic range.by/2
export function range_by(range, step) {
  const [first, last] = range_bounds(range);
  if (step === 0) return fail("a range's step cannot be 0");
  if (!isStepped(first, last)) return fail("Float ranges cannot be stepped");
  return step === 1 ? range_make(first, last) : new Tagged("Range", [first, last, step]);
}

// intrinsic range.bounds/1
export const range_bounds = (range) => [range.fields[0], range.fields[1]];

// intrinsic range.first/1
export const range_first = (range) => range.fields[0];

// intrinsic range.last/1
export const range_last = (range) => range.fields[1];

// intrinsic range.step/1
export const range_step = (range) => (range.fields.length === 3 ? range.fields[2] : 1);

// intrinsic range.items/1
/** @returns {Value} */
export function range_items(range) {
  const [first, last] = range_bounds(range);
  const step = range_step(range);
  if (!isStepped(first, last)) return fail("Float ranges cannot be enumerated");
  const items = [];
  const end = placeOf(last);
  for (let at = placeOf(first); step > 0 ? at <= end : at >= end; at = add(at, step, "")) {
    items.push(isChar(first) ? char(at) : at);
  }
  return listOf(items);
}

// intrinsic range.reverse/1
/** From the last element there is, which the end need not be. */
export function range_reverse(range) {
  const [first, last] = range_bounds(range);
  if (!isStepped(first, last)) return fail("Float ranges cannot be enumerated");
  const step = range_step(range);
  const start = placeOf(first);
  const steps = div(sub(placeOf(last), start, ""), step, "");
  if (step > 0 ? placeOf(last) < start : placeOf(last) > start) return range;
  const end = add(start, mul(steps, step, ""), "");
  return range_by(range_make(isChar(first) ? char(end) : end, first), neg(step));
}

// intrinsic range.member/2
export function range_member(range, value) {
  const [first, last] = range_bounds(range);
  if (!isStepped(first, last)) return atLeast(value, first) && atMost(value, last);
  if (!isStepped(first, value)) return false;
  const [start, end, at] = [first, last, value].map(placeOf);
  const step = range_step(range);
  if (step > 0 ? at < start || at > end : at > start || at < end) return false;
  return rem(sub(at, start, ""), step) === 0;
}

// ── Lists ───────────────────────────────────────────────────────────────────

const just = (value) => new Tagged("Just", [value]);

/** The elements of an array as a list, before those of `tail`. */
const listOf = (elements, tail = nil) =>
  elements.reduceRight((rest, element) => new Cons(element, rest), tail);

/** The elements of a list or a range, in an array. @param {Value} value @returns {Value[]} */
function elementsOf(value) {
  const list = value instanceof Tagged && value.tag === "Range" ? range_items(value) : value;
  if (!isList(list)) return fail("the elements of a value that is not a list");
  const elements = [];
  for (let rest = list; rest instanceof Cons; rest = rest.tail) elements.push(rest.head);
  return elements;
}

/** A list where it can be used as it is, without the array. */
const asList = (value) => (isList(value) ? value : listOf(elementsOf(value)));

// intrinsic list.length/1
export function list_length(list) {
  let count = 0;
  for (let rest = list; rest instanceof Cons; rest = rest.tail) count++;
  return count;
}

// intrinsic list.at/2
export function list_at(list, index) {
  if (typeof index !== "number" || index < 0) return atom("None");
  let rest = list;
  for (let left = index; left > 0 && rest instanceof Cons; left--) rest = rest.tail;
  return rest instanceof Cons ? just(rest.head) : atom("None");
}

/** Whether it counts as true. */
const isTruthy = (value) => value !== false && value !== atom("None") && value !== voidValue;

// intrinsic list.find/2
export function list_find(list, block) {
  for (let rest = asList(list); rest instanceof Cons; rest = rest.tail) {
    if (isTruthy(apply(block, rest.head))) return just(rest.head);
  }
  return atom("None");
}

/** The first element whose key no other's `wins` against. */
function best(list, keyOf, wins) {
  const elements = elementsOf(list);
  if (elements.length === 0) return atom("None");
  let found = elements[0];
  let foundKey = keyOf(found);
  for (const element of elements.slice(1)) {
    const key = keyOf(element);
    if (wins(order(key, foundKey))) [found, foundKey] = [element, key];
  }
  return just(found);
}

const itself = (value) => value;
const isGreater = (against) => against > 0;
const isLess = (against) => against < 0;

// intrinsic list.max/1
export const list_max = (list) => best(list, itself, isGreater);

// intrinsic list.min/1
export const list_min = (list) => best(list, itself, isLess);

// intrinsic list.maxBy/2
export const list_maxBy = (list, block) => best(list, (item) => apply(block, item), isGreater);

// intrinsic list.minBy/2
export const list_minBy = (list, block) => best(list, (item) => apply(block, item), isLess);

// intrinsic list.first/1
export const list_first = (list) => (list instanceof Cons ? just(list.head) : atom("None"));

// intrinsic list.last/1
export function list_last(list) {
  const elements = elementsOf(list);
  return elements.length === 0 ? atom("None") : just(elements[elements.length - 1]);
}

// intrinsic list.reverse/1
export const list_reverse = (list) => listOf(elementsOf(list).reverse());

// intrinsic list.push/2
export const list_push = (list, value) => listOf(elementsOf(list), new Cons(value, nil));

// intrinsic lists.append/2
export const lists_append = (first, second) => listOf(elementsOf(first), second);

// intrinsic list.take/2
export function list_take(list, count) {
  const taken = [];
  for (let rest = asList(list); rest instanceof Cons && taken.length < count; rest = rest.tail) {
    taken.push(rest.head);
  }
  return listOf(taken);
}

// intrinsic list.drop/2
export function list_drop(list, count) {
  let rest = asList(list);
  for (let dropped = 0; dropped < count && rest instanceof Cons; dropped++) rest = rest.tail;
  return rest;
}

// intrinsic list.sum/1
export const list_sum = (list) => elementsOf(list).reduce((sum, element) => add(sum, element, ""), 0);

// intrinsic list.fillRest/2
/** Ends a list that is being built, or goes on with it: nothing else has seen it yet. */
export function list_fillRest(last, rest) {
  last.tail = rest;
  return voidValue;
}

// intrinsic list.filledRest/1
export const list_filledRest = (first) => first.tail;

// intrinsic lists.reverse/2
/** The elements of `list` from the last to the first, and then those of `tail`. */
export function lists_reverse(list, tail) {
  let reversed = tail;
  for (let rest = list; isCons(rest); rest = rest.tail) reversed = new Cons(rest.head, reversed);
  return reversed;
}

// intrinsic list.product/1
export const list_product = (list) => elementsOf(list).reduce((product, element) => mul(product, element, ""), 1);

// intrinsic list.map/2
export const list_map = (list, block) => listOf(elementsOf(list).map((item) => apply(block, item)));

// intrinsic list.flatMap/2
export const list_flatMap = (list, block) =>
  listOf(elementsOf(list).flatMap((item) => elementsOf(apply(block, item))));

// intrinsic list.foldLeft/3
export const list_foldLeft = (list, first, block) =>
  elementsOf(list).reduce((value, item) => apply(block, value, item), first);

/** Whether a block holds for an item. */
const holds = (block) => (item) => isTruthy(apply(block, item));

// intrinsic list.filter/2
export const list_filter = (list, block) => listOf(elementsOf(list).filter(holds(block)));

// intrinsic list.reject/2
export const list_reject = (list, block) =>
  listOf(elementsOf(list).filter((item) => !holds(block)(item)));

// intrinsic list.indexOf/2
export function list_indexOf(list, value) {
  const at = elementsOf(list).findIndex((item) => same(value, item));
  return at < 0 ? atom("None") : just(at);
}

// intrinsic list.member/2
export const list_member = (value, list) => list_indexOf(list, value) !== atom("None");

// intrinsic list.partition/2
export function list_partition(list, block) {
  const [chosen, others] = [[], []];
  for (const item of elementsOf(list)) (holds(block)(item) ? chosen : others).push(item);
  return [listOf(chosen), listOf(others)];
}

// intrinsic list.all?/2
export const list_all_ = (list, block) => elementsOf(list).every(holds(block));

// intrinsic list.any?/2
export const list_any_ = (list, block) => elementsOf(list).some(holds(block));

// intrinsic list.join/1
export const list_join_1 = (list) => list_join_2(list, "");

// intrinsic list.join/2
export const list_join_2 = (list, between) => elementsOf(list).map(show).join(show(between));

// intrinsic list.count/2
export const list_count = (list, block) => elementsOf(list).filter(holds(block)).length;

// intrinsic list.each/2
export function list_each(list, block) {
  for (let rest = asList(list); rest instanceof Cons; rest = rest.tail) apply(block, rest.head);
  return voidValue;
}

/** What the block gives for each item, one after the other. */
function* resultsOf(list, block) {
  const results = [];
  for (const item of elementsOf(list)) results.push(yield* apply$waiting(block, item));
  return results;
}

/** The items the block holds for, or does not. */
function* chosenOf(list, block, wanted) {
  const chosen = [];
  for (const item of elementsOf(list)) {
    if (isTruthy(yield* apply$waiting(block, item)) === wanted) chosen.push(item);
  }
  return chosen;
}

/** The first item for which the block says `wanted`, in an array. */
function* firstOf(list, block, wanted) {
  for (let rest = asList(list); rest instanceof Cons; rest = rest.tail) {
    if (isTruthy(yield* apply$waiting(block, rest.head)) === wanted) return [rest.head];
  }
  return undefined;
}

function* best$waiting(list, block, wins) {
  const keys = yield* resultsOf(list, block);
  let at = 0;
  return best(list, () => keys[at++], wins);
}

// blocks list.each/2
export function* list_each$waiting(list, block) {
  for (let rest = asList(list); rest instanceof Cons; rest = rest.tail) yield* apply$waiting(block, rest.head);
  return voidValue;
}
// blocks list.map/2
export function* list_map$waiting(list, block) { return listOf(yield* resultsOf(list, block)); }
// blocks list.flatMap/2
export function* list_flatMap$waiting(list, block) {
  return listOf((yield* resultsOf(list, block)).flatMap(elementsOf));
}
// blocks list.foldLeft/3
export function* list_foldLeft$waiting(list, first, block) {
  let value = first;
  for (const item of elementsOf(list)) value = yield* apply$waiting(block, value, item);
  return value;
}
// blocks list.filter/2
export function* list_filter$waiting(list, block) { return listOf(yield* chosenOf(list, block, true)); }
// blocks list.reject/2
export function* list_reject$waiting(list, block) { return listOf(yield* chosenOf(list, block, false)); }
// blocks list.count/2
export function* list_count$waiting(list, block) { return (yield* chosenOf(list, block, true)).length; }
// blocks list.partition/2
export function* list_partition$waiting(list, block) {
  const holding = (yield* resultsOf(list, block)).map(isTruthy);
  const where = (wanted) => listOf(elementsOf(list).filter((_, i) => holding[i] === wanted));
  return [where(true), where(false)];
}
// blocks list.find/2
export function* list_find$waiting(list, block) {
  const found = yield* firstOf(list, block, true);
  return found ? just(found[0]) : atom("None");
}
// blocks list.any?/2
export function* list_any_$waiting(list, block) { return (yield* firstOf(list, block, true)) !== undefined; }
// blocks list.all?/2
export function* list_all_$waiting(list, block) { return (yield* firstOf(list, block, false)) === undefined; }
// blocks list.maxBy/2
export const list_maxBy$waiting = (list, block) => best$waiting(list, block, isGreater);
// blocks list.minBy/2
export const list_minBy$waiting = (list, block) => best$waiting(list, block, isLess);

// intrinsic list.flatten/1
export const list_flatten = (list) => listOf(elementsOf(list).flatMap(elementsOf));

// intrinsic list.get/2
export const list_get_2 = list_at;

// intrinsic list.get/3
export function list_get_3(list, index, otherwise) {
  const found = list_at(list, index);
  return found instanceof Tagged ? found.fields[0] : otherwise;
}

// intrinsic list.sort/1
export const list_sort_1 = (list) => listOf(elementsOf(list).sort(order));

/**
 * In the order a block gives, which keeps those it does not tell apart as they are.
 * `Array.sort` may ask of two the other way round, and cannot wait.
 */
function* sorted(items, block) {
  if (items.length < 2) return items;
  const half = items.length >> 1;
  const left = yield* sorted(items.slice(0, half), block);
  const right = yield* sorted(items.slice(half), block);
  const merged = [];
  let [l, r] = [0, 0];
  while (l < left.length && r < right.length) {
    const isAfter = (yield* apply$waiting(block, left[l], right[r])) === atom("Greater");
    merged.push(isAfter ? right[r++] : left[l++]);
  }
  return [...merged, ...left.slice(l), ...right.slice(r)];
}

// intrinsic list.sort/2
export const list_sort_2 = (list, block) => listOf(sorted(elementsOf(list), block).next().value);

// blocks list.sort/2
export function* list_sort_2$waiting(list, block) { return listOf(yield* sorted(elementsOf(list), block)); }

// intrinsic lists.all/2
/** Whether all elements are of a type, for a pattern. */
export const lists_all = (test, list) => elementsOf(list).every((item) => test(item) === true);

// intrinsic list.sortKeyed/1
/** Pairs of a key and an element, in the order of the keys. */
export const list_sortKeyed = (pairs) => listOf(elementsOf(pairs).sort((a, b) => order(a[0], b[0])));

// intrinsic tuple.items/1
export const tuple_items = (value) => (Array.isArray(value) ? listOf(value) : isList(value) ? value : nil);

// intrinsic value.tuple_to_list/1
export const value_tuple_to_list = tuple_items;

// intrinsic list.uniq/1
export function list_uniq(list) {
  const elements = elementsOf(list);
  if (elements.some(ordersItself)) {
    return listOf(elements.filter((item, i) => !elements.slice(0, i).some((kept) => same(kept, item))));
  }
  let seen = emptyMap;
  return listOf(elements.filter((item) => {
    if (find(seen, item)) return false;
    seen = map_put(seen, item, true);
    return true;
  }));
}

/** Whether its type, or that of something in it, says how it compares. */
function ordersItself(value) {
  if (shapeOf(value)?.compare) return true;
  if (value instanceof Cons) return elementsOf(value).some(ordersItself);
  if (value instanceof MapNode) return entriesOf(value).some((each) => ordersItself(each.key) || ordersItself(each.value));
  return isAnyTuple(value) && (value instanceof Tagged ? value.fields : value).some(ordersItself);
}

// intrinsic list.zip/2
export function list_zip(list, other) {
  const others = elementsOf(other);
  return listOf(elementsOf(list).slice(0, others.length).map((item, i) => [item, others[i]]));
}

// intrinsic fun.applyItem/2
export const fun_applyItem = apply;

// blocks fun.applyItem/2
export const fun_applyItem$waiting = apply$waiting;

// blocks fun.applyIndexed/3
export function* fun_applyIndexed$waiting(block, item, index) {
  if (block.length === 1) return yield* called(block, item);
  return block.length > 2 && isTuple(item, block.length - 1)
    ? yield* called(block, ...item, index) : yield* apply$waiting(block, item, index);
}

// intrinsic fun.applyIndexed/3
/** With an item and its index, which comes last: after the parts of a tuple where it takes them. */
export function fun_applyIndexed(block, item, index) {
  if (block.length === 1) return block(item);
  return block.length > 2 && isTuple(item, block.length - 1) ? block(...item, index) : apply(block, item, index);
}

// ── Maps ────────────────────────────────────────────────────────────────────
//
// A tree in the order of its keys, which is Erlang's order of terms: `1` and
// `1.0` are one key. No side of a node is more than three times the other, so
// a tree is not deep, and a changed one shares what did not change.

const sizeOf = (map) => (map instanceof MapNode ? map.size : 0);

/** Which sort of key comes first. */
function keyRank(key) {
  if (isNumber(key)) return 0;
  if (isAtom(key)) return 1;
  if (isTagged(key, "Measure", 3)) return fail("a measure cannot be the key of a map yet");
  if (isAnyTuple(key)) return 2;
  if (isMap(key)) return 3;
  if (key === nil) return 4;
  if (key instanceof Cons) return 5;
  return typeof key === "string" ? 6 : fail("a value of this type cannot be the key of a map");
}

/** The order of keys, which a type's own `compare` does not change. */
function keyOrder(a, b) {
  for (;;) {
    if (a === b) return 0;
    if (typeof a === "string" && typeof b === "string") return compareText(a, b);
    const rank = keyRank(a);
    if (rank !== keyRank(b)) return rank - keyRank(b);
    switch (rank) {
      case 0: return compare(a, b);
      case 1: return compareText(atomText(a), atomText(b));
      case 3:
        if (sizeOf(a) !== sizeOf(b)) return sizeOf(a) - sizeOf(b);
        return keyOrder(map_keys(a), map_keys(b)) || keyOrder(map_values(a), map_values(b));
      case 5: {
        const first = keyOrder(a.head, b.head);
        if (first !== 0) return first;
        a = a.tail;
        b = b.tail;
        continue;
      }
      default: {
        const size = tupleSize(a);
        if (size !== tupleSize(b)) return size - tupleSize(b);
        for (let i = 1; i <= size; i++) {
          const part = keyOrder(field(a, i), field(b, i));
          if (part !== 0) return part;
        }
        return 0;
      }
    }
  }
}

/** A node where one side may have become too large for the other. */
function balanced(key, value, left, right) {
  if (sizeOf(left) + sizeOf(right) > 1) {
    if (sizeOf(right) > 3 * sizeOf(left)) {
      const { left: inner, right: outer } = right;
      if (sizeOf(inner) < 2 * sizeOf(outer)) {
        return new MapNode(right.key, right.value, new MapNode(key, value, left, inner), outer);
      }
      return new MapNode(inner.key, inner.value, new MapNode(key, value, left, inner.left),
        new MapNode(right.key, right.value, inner.right, outer));
    }
    if (sizeOf(left) > 3 * sizeOf(right)) {
      const { left: outer, right: inner } = left;
      if (sizeOf(inner) < 2 * sizeOf(outer)) {
        return new MapNode(left.key, left.value, outer, new MapNode(key, value, inner, right));
      }
      return new MapNode(inner.key, inner.value, new MapNode(left.key, left.value, outer, inner.left),
        new MapNode(key, value, inner.right, right));
    }
  }
  return new MapNode(key, value, left, right);
}

/** The node of a key, or undefined. @returns {MapNode | undefined} */
function find(map, key) {
  let at = map;
  while (at instanceof MapNode) {
    const against = keyOrder(key, at.key);
    if (against === 0) return at;
    at = against < 0 ? at.left : at.right;
  }
  return undefined;
}

/** The nodes of a map, in order. @returns {MapNode[]} */
function entriesOf(map) {
  if (!isMap(map)) return fail("the entries of a value that is not a map");
  const entries = [];
  const walk = (node) => {
    if (!(node instanceof MapNode)) return;
    walk(node.left);
    entries.push(node);
    walk(node.right);
  };
  walk(map);
  return entries;
}

// intrinsic map.put/3
/** A key that is there stays as it was written. */
export function map_put(map, key, value) {
  if (!(map instanceof MapNode)) return new MapNode(key, value, emptyMap, emptyMap);
  const against = keyOrder(key, map.key);
  if (against === 0) return new MapNode(map.key, value, map.left, map.right);
  return against < 0
    ? balanced(map.key, map.value, map_put(map.left, key, value), map.right)
    : balanced(map.key, map.value, map.left, map_put(map.right, key, value));
}

/** Two sides without what was between them. */
function joined(left, right) {
  if (left === emptyMap) return right;
  if (right === emptyMap) return left;
  let first = right;
  while (first.left instanceof MapNode) first = first.left;
  return balanced(first.key, first.value, left, map_delete(right, first.key));
}

// intrinsic map.delete/2
export function map_delete(map, key) {
  if (!(map instanceof MapNode)) return emptyMap;
  const against = keyOrder(key, map.key);
  if (against === 0) return joined(map.left, map.right);
  return against < 0
    ? balanced(map.key, map.value, map_delete(map.left, key), map.right)
    : balanced(map.key, map.value, map.left, map_delete(map.right, key));
}

// intrinsic map.get/2
export function map_get(map, key) {
  const found = find(map, key);
  return found ? just(found.value) : atom("None");
}

// intrinsic map.getWithDefault/3
export function map_getWithDefault(map, key, otherwise) {
  const found = find(map, key);
  return found ? found.value : otherwise;
}

// intrinsic map.has?/2
export const map_has_ = (map, key) => find(map, key) !== undefined;

// intrinsic map.count/1
export const map_count = sizeOf;

// intrinsic map.keys/1
export const map_keys = (map) => listOf(entriesOf(map).map((entry) => entry.key));

// intrinsic map.values/1
export const map_values = (map) => listOf(entriesOf(map).map((entry) => entry.value));

// intrinsic map.entries/1
export const map_entries = (map) => listOf(entriesOf(map).map((entry) => [entry.key, entry.value]));

// intrinsic map.fromEntries/1
export const map_fromEntries = (entries) =>
  elementsOf(entries).reduce((map, [key, value]) => map_put(map, key, value), emptyMap);

// intrinsic map.merge/2
export const map_merge = (map, other) =>
  entriesOf(other).reduce((merged, entry) => map_put(merged, entry.key, entry.value), map);

// What the compiler reads and writes maps with itself, the key first.

// intrinsic maps.from_list/1
export const maps_from_list = map_fromEntries;

// intrinsic maps.is_key/2
export const maps_is_key = (key, map) => map_has_(map, key);

// intrinsic maps.get/2
export const maps_get_2 = (key, map) => find(map, key)?.value ?? fail("a key that a map does not have");

// intrinsic maps.get/3
export const maps_get_3 = (key, map, otherwise) => map_getWithDefault(map, key, otherwise);

// intrinsic maps.put/3
export const maps_put = (key, value, map) => map_put(map, key, value);

// ── Strings ─────────────────────────────────────────────────────────────────

/** @param {Value} value @returns {string} */
const textOf = (value) =>
  typeof value === "string" ? value : fail("the text of a value that is not a String");

/** Where the code point after `count` others starts. @param {string} text */
function after(text, count) {
  let at = 0;
  for (let passed = 0; passed < count && at < text.length; passed++) {
    at += /** @type {number} */ (text.codePointAt(at)) > 0xffff ? 2 : 1;
  }
  return at;
}

// intrinsic string.count/1
export function string_count(string) {
  let count = 0;
  for (const _ of textOf(string)) count++;
  return count;
}

// intrinsic string.chars/1
export const string_chars = (string) => listOf(Array.from(textOf(string), charOf));

/** The Char that a text starts with. @param {string} text */
const charOf = (text) => char(/** @type {number} */ (text.codePointAt(0)));

// intrinsic string.fromChars/1
export const string_fromChars = (list) => elementsOf(list).map(charText).join("");

// intrinsic string.fromCodepoint/1
export const string_fromCodepoint = (value) =>
  value >= 0 && value <= 0x10ffff && !(value >= 0xd800 && value <= 0xdfff)
    ? just(String.fromCodePoint(value)) : atom("None");

// intrinsic string.at/2
export function string_at(string, index) {
  if (index < 0) return atom("None");
  const at = after(textOf(string), index);
  return at < string.length ? just(charAt(string, index)) : atom("None");
}

/** Whether it is a String of `count` characters or more. */
export const hasCharacters = (value, count) =>
  typeof value === "string" && (count === 0 || after(value, count - 1) < value.length);

/** Whether it is a String of `count` characters. */
export const isCharacters = (value, count) =>
  hasCharacters(value, count) && after(value, count) === value.length;

/** The Char at `index`, which there is. */
export const charAt = (string, index) => charOf(string.slice(after(string, index)));

// intrinsic string.find/2
export function string_find(string, part) {
  const at = textOf(string).indexOf(textOf(part));
  return at < 0 ? atom("None") : just(string_count(string.slice(0, at)));
}

// intrinsic string.lines/1
export function string_lines(string) {
  const lines = textOf(string).split("\n").map((line) => (line.endsWith("\r") ? line.slice(0, -1) : line));
  if (lines[lines.length - 1] === "") lines.pop();
  return listOf(lines);
}

// intrinsic string.take/2
export const string_take = (string, count) => textOf(string).slice(0, after(string, count));

// intrinsic string.drop/2
export const string_drop = (string, count) => textOf(string).slice(after(string, count));

// intrinsic string.contains?/2
export const string_contains_ = (string, part) => textOf(string).includes(textOf(part));

// intrinsic string.startsWith?/2
export const string_startsWith_ = (string, start) => textOf(string).startsWith(textOf(start));

// intrinsic string.endsWith?/2
export const string_endsWith_ = (string, end) => textOf(string).endsWith(textOf(end));

// intrinsic string.replace/3
export function string_replace(string, part, by) {
  const other = textOf(by);
  // An empty part is before each character and at the end.
  if (textOf(part) === "") return other + [...textOf(string)].map((each) => each + other).join("");
  return textOf(string).split(part).join(other);
}

// Unicode's White_Space, where JavaScript's own takes U+FEFF too and not U+0085.
const space = "[\\t-\\r \\x85\\xa0\\u1680\\u2000-\\u200a\\u2028\\u2029\\u202f\\u205f\\u3000]+";
const spaces = new RegExp(space);
const spaceBefore = new RegExp(`^${space}`);
const isSpace = new RegExp(`^${space}$`);

// intrinsic string.split/1
/** Its words. */
export const string_split_1 = (string) =>
  listOf(textOf(string).split(spaces).filter((word) => word !== ""));

// intrinsic string.split/4
/** At most `limit` fields if that is above zero, without the empty ones for `trim`. */
export function string_split_4(string, separator, limit, trim) {
  if (isTagged(separator, "Regex.Regex", 1)) return splitBy(separator, textOf(string), limit, trim);
  const fields = [];
  let rest = textOf(string);
  const atMost = limit > 0 ? limit : Infinity;
  if (textOf(separator) === "") {
    const each = [...rest];
    return listOf(each.length > atMost ? [...each.slice(0, atMost - 1), each.slice(atMost - 1).join("")] : each);
  }
  const keep = (field) => {
    if (field !== "" || !trim) fields.push(field);
  };
  for (;;) {
    const at = fields.length < atMost - 1 ? rest.indexOf(separator) : -1;
    if (at < 0) break;
    keep(rest.slice(0, at));
    rest = rest.slice(at + separator.length);
  }
  keep(rest);
  return listOf(fields);
}

// intrinsic string.trimStart/1
export const string_trimStart = (string) => textOf(string).replace(spaceBefore, "");

// intrinsic string.trimEnd/1
export function string_trimEnd(string) {
  let end = textOf(string).length;
  while (end > 0 && isSpace.test(string[end - 1])) end--;
  return string.slice(0, end);
}

// intrinsic string.trim/1
export const string_trim = (string) => string_trimEnd(string_trimStart(string));

/** One by one: JavaScript looks around a final sigma. */
const eachCharacter = (string, change) => [...textOf(string)].map(change).join("");

// intrinsic string.upperCase/1
/** A Char's is one Char, where a String may grow: 'ß' stays, "ß" is "SS". */
export function string_upperCase(value) {
  if (!isChar(value)) return eachCharacter(value, (each) => each.toUpperCase());
  const text = charText(value);
  const upper = text.toUpperCase();
  if (isOne(upper)) return charOf(upper);
  // A Greek letter with an iota below has one with an iota beside it.
  const beside = [8, 9].map((step) => char(value.fields[0] + step));
  return beside.find((each) => charText(each).toLowerCase() === text) ?? value;
}

// intrinsic string.lowerCase/1
export const string_lowerCase = (value) =>
  isChar(value) ? charOf(charText(value).toLowerCase()) : eachCharacter(value, (each) => each.toLowerCase());

/** Whether it is one character. @param {string} text */
const isOne = (text) => after(text, 1) === text.length;

// ── Characters ──────────────────────────────────────────────────────────────

// intrinsic char.codepoint/1
export const char_codepoint = (value) => value.fields[0];

/** Whether a Char is one of those `kind` finds. */
const isOf = (kind) => (value) => kind.test(charText(value));

// intrinsic char.is_digit/1
export const char_is_digit = isOf(/^[0-9]$/);

// intrinsic char.is_alpha/1
export const char_is_alpha = isOf(/^\p{L}$/u);

// intrinsic char.is_letter/1
export const char_is_letter = char_is_alpha;

// intrinsic char.is_upper/1
export const char_is_upper = isOf(/^\p{Lu}$/u);

// intrinsic char.is_lower/1
export const char_is_lower = isOf(/^\p{Ll}$/u);

// intrinsic char.is_space/1
export const char_is_space = isOf(isSpace);

// ── Records ─────────────────────────────────────────────────────────────────

// intrinsic type.updateRecord/3
export function type_updateRecord(record, name, value) {
  const at = shapeOf(record)?.fields?.indexOf(name.name) ?? -1;
  if (at < 0) return fail("only a field that a record has can be assigned");
  return new Tagged(record.tag, record.fields.map((each, i) => (i === at ? value : each)));
}

/**
 * Gives every type there is, as `("record", "Point", fields)` with a tuple of name,
 * type, whether it is optional, whether it has a default, and that as a function;
 * and `("sum", "Shape", constructors)` with a tuple of name, types and tag.
 * @type {() => Value}
 */
let describeTypes;

/** @type {Map<string, {name: string, parts: Value[][]}> | undefined} */
let layouts;

export function setLayouts(describe) {
  describeTypes = describe;
}

/**
 * The fields of the record type `name`, or the constructors of a sum type: that
 * exact one, the one its last part names, or the only one that ends in it.
 * @param {"record" | "sum"} kind @returns {{name: string, parts: Value[][]} | undefined}
 */
function layoutOf(kind, name) {
  layouts ??= new Map(elementsOf(describeTypes()).map(([of, type, parts]) => [`${of} ${type}`, { name: type, parts: elementsOf(parts) }]));
  const exact = layouts.get(`${kind} ${name}`) ?? layouts.get(`${kind} ${name.split(".").pop()}`);
  if (exact) return exact;
  const ending = [...layouts.keys()].filter((each) => each.startsWith(`${kind} `) && each.endsWith(`.${name}`));
  return ending.length === 1 ? layouts.get(ending[0]) : undefined;
}

// intrinsic type.recordValues/1
/** A record's fields, in the order they are declared in. */
export const type_recordValues = (value) =>
  value instanceof Tagged && shapeOf(value)?.fields ? just(listOf(value.fields)) : atom("None");

// intrinsic type.recordField/2
export function type_recordField(value, name) {
  const at = value instanceof Tagged ? shapeOf(value)?.fields?.indexOf(name.name) ?? -1 : -1;
  return at < 0 ? atom("None") : just(value.fields[at]);
}

// intrinsic type.fieldLayoutsOf/1
export const type_fieldLayoutsOf = (name) =>
  listOf((layoutOf("record", name)?.parts ?? []).map((field) => field.slice(0, 4)));

// intrinsic type.fieldsOf/1
export const type_fieldsOf = (name) => listOf((layoutOf("record", name)?.parts ?? []).map(([field]) => field));

// intrinsic type.constructorLayoutsOf/1
export const type_constructorLayoutsOf = (name) =>
  listOf((layoutOf("sum", name)?.parts ?? []).map(([constructor, types]) => [constructor, types]));

// intrinsic type.constructorsOf/1
export const type_constructorsOf = (name) =>
  listOf((layoutOf("sum", name)?.parts ?? []).map(([constructor]) => constructor));

/** `List<Integer>`, of a value of `Type`. */
function writtenType({ fields: [name, args] }) {
  const inner = elementsOf(args).map(writtenType);
  return inner.length === 0 ? name : `${name}<${inner.join(", ")}>`;
}

const checkedTypes = new Set([
  "String", "Integer", "Float", "Bool", "Char", "List", "Map", "Range", "Result", "Tuple", "Function",
]);

/** Whether `value` may be where a value of `type` is declared. */
function accepts(type, value) {
  const [name, args] = type.fields;
  const [first, second] = elementsOf(args);
  if (name === "Any") return true;
  if (name === "Optional") {
    if (value === atom("None")) return true;
    return isTagged(value, "Just", 1) && (!first || accepts(first, value.fields[0]));
  }
  if (name === "List" && first && isList(value)) return elementsOf(value).every((each) => accepts(first, each));
  if (name === "Map" && second && isMap(value)) {
    return elementsOf(map_entries(value)).every(([key, each]) => accepts(first, key) && accepts(second, each));
  }
  const actual = type_ofValue(value).fields[0];
  return actual === name || actual.endsWith(`.${name}`) || name.endsWith(`.${actual}`) ||
    !(checkedTypes.has(name) || layoutOf("record", name) || layoutOf("sum", name));
}

const errorOf = (message) => new Tagged("Error", [message]);

const quotedKey = (key) => (typeof key === "string" ? `"${key}"` : prelude_showValue(key));

// intrinsic type.construct/2
/** A record of the type `name` with these fields, by their names. */
export function type_construct(name, values) {
  const layout = layoutOf("record", name);
  if (!layout) return errorOf(`not a record type: ${name}`);
  if (!isMap(values)) return errorOf("expected a map of field values");
  const unknown = elementsOf(map_keys(values)).filter((key) => !layout.parts.some(([field]) => field === key));
  if (unknown.length > 0) return errorOf(`unknown field ${quotedKey(unknown[0])} for ${name}`);
  const fields = [];
  for (const [field, type, optional, hasDefault, makeDefault] of layout.parts) {
    const found = map_get(values, field);
    const isGiven = found !== atom("None") && !(optional && found.fields[0] === atom("JSON.Null"));
    if (!isGiven) {
      if (!hasDefault && !optional) return errorOf(`missing field "${field}" for ${name}`);
      fields.push(hasDefault ? apply(makeDefault) : atom("None"));
      continue;
    }
    const value = found.fields[0];
    const [inner] = elementsOf(type.fields[1]);
    if (accepts(type, value)) {
      fields.push(value);
    } else if (optional && inner && accepts(inner, value)) {
      fields.push(just(value));
    } else {
      return errorOf(
        `field "${field}" of ${name} expects ${writtenType(type)}, got ${writtenType(type_ofValue(value))}`);
    }
  }
  return new Tagged("Ok", [fields.length === 0 ? atom(layout.name) : new Tagged(layout.name, fields)]);
}

// intrinsic type.constructVariant/3
/** A value of the sum type `name`, by its constructor's name. */
export function type_constructVariant(name, constructor, args) {
  const layout = layoutOf("sum", name);
  if (!layout) return errorOf(`not a sum type: ${name}`);
  const found = layout.parts.find(([each]) => each === constructor);
  if (!found) return errorOf(`${name} has no constructor ${constructor}`);
  const types = elementsOf(found[1]);
  const given = elementsOf(args);
  if (types.length !== given.length) {
    return errorOf(`${constructor} takes ${types.length} argument(s), got ${given.length}`);
  }
  const wrong = types.findIndex((type, i) => !accepts(type, given[i]));
  if (wrong >= 0) {
    return errorOf(
      `${constructor} expects ${writtenType(types[wrong])}, got ${writtenType(type_ofValue(given[wrong]))}`);
  }
  return new Tagged("Ok", [given.length === 0 ? atom(found[2]) : new Tagged(found[2], given)]);
}

// intrinsic io.call_field_or_fail/5
/** A function that a field of a record holds, called as a function of it. */
export function io_call_field_or_fail(record, name, args, site, _context) {
  const at = shapeOf(record)?.fields?.indexOf(name) ?? -1;
  if (at >= 0 && typeof record.fields[at] === "function") return apply(record.fields[at], ...elementsOf(args));
  return failAt(site, `the function ${name} of a value of the type ${typeName(record)} cannot be found yet`);
}

// blocks io.call_field_or_fail/5
export function* io_call_field_or_fail$waiting(record, name, args, site, context) {
  const at = shapeOf(record)?.fields?.indexOf(name) ?? -1;
  if (at >= 0 && isWaiting(record.fields[at])) return yield* apply$waiting(record.fields[at], ...elementsOf(args));
  return io_call_field_or_fail(record, name, args, site, context);
}

// ── For any type ────────────────────────────────────────────────────────────
//
// Library functions that find the one for the type of their argument, and so
// reach every type there is. These serve the types there are here, and fail for
// the rest.

// intrinsic prelude.==/2
export const prelude___ = same;

// intrinsic prelude.compare/2
export function prelude_compare(a, b) {
  const found = order(a, b);
  return atom(found < 0 ? "Less" : found > 0 ? "Greater" : "Equal");
}

// intrinsic number.eq/2
export const number_eq = prelude___;

// intrinsic number.neq/2
export const number_neq = (a, b) => !prelude___(a, b);

/** Whether it is a String or a Char. */
const isText = (value) => typeof value === "string" || isChar(value);

// intrinsic number.add/2
export function number_add(a, b) {
  if (isText(a) && isText(b)) return show(a) + show(b);
  if (isList(a) && isList(b)) return lists_append(a, b);
  return add(a, b, "");
}
// intrinsic number.sub/3
export const number_sub = sub;
// intrinsic number.mul/3
export const number_mul = mul;
// intrinsic number.divide/3
export const number_divide = div;
// intrinsic number.lt/3
export const number_lt = (a, b, _site) => less(a, b);
// intrinsic number.gt/3
export const number_gt = (a, b, _site) => greater(a, b);
// intrinsic number.lte/3
export const number_lte = (a, b, _site) => atMost(a, b);
// intrinsic number.gte/3
export const number_gte = (a, b, _site) => atLeast(a, b);

// ── Bytes ───────────────────────────────────────────────────────────────────

/**
 * A text's UTF-8, kept for the last long one: a parser asks for its input again and
 * again, and for short texts in between.
 */
let encoded = { text: "", bytes: new Uint8Array() };
const encoder = new TextEncoder();
const shortText = 128;

function bytesOf(text) {
  if (text.length <= shortText) return encoder.encode(text);
  if (encoded.text !== text) encoded = { text, bytes: encoder.encode(text) };
  // Of two equal texts this one is asked for next, and compares at once with itself.
  else encoded.text = text;
  return encoded.bytes;
}

/** Whether each character of the text is one byte. */
const isOneByteEach = (text) => bytesOf(text).length === text.length;

// intrinsic string.byteSize/1
export const string_byteSize = (string) => (typeof string === "string" ? bytesOf(string).length : 0);

// intrinsic string.bytes/1
export const string_bytes = (string) => (typeof string === "string" ? listOf([...bytesOf(string)]) : nil);

/** The text of `count` bytes from the one at `from`. */
function textAt(string, from, count) {
  return isOneByteEach(string)
    ? string.slice(from, from + count)
    : new TextDecoder("utf-8", { ignoreBOM: true }).decode(bytesOf(string).subarray(from, from + count));
}

// intrinsic string.byteSlice/3
export function string_byteSlice(string, from, count) {
  if (typeof string !== "string" || !isInteger(from) || !isInteger(count)) return "";
  const start = Math.min(Math.max(Number(from), 0), bytesOf(string).length);
  return textAt(string, start, Math.max(Number(count), 0));
}

// intrinsic string.charAtByte/2
export function string_charAtByte(string, at) {
  if (typeof string !== "string" || typeof at !== "number") return atom("None");
  const first = bytesOf(string)[at];
  // None past the end, and none in the middle of a character.
  if (first === undefined || (first & 0xc0) === 0x80) return atom("None");
  return just(charOf(textAt(string, at, first < 0x80 ? 1 : first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4)));
}

// intrinsic string.fromBytes/1
export function string_fromBytes(values) {
  const bytes = elementsOf(values);
  const wrong = bytes.findIndex((byte) => !(typeof byte === "number" && byte >= 0 && byte < 256));
  const at = wrong < 0 ? notUtf8(bytes) : wrong;
  return at < 0
    ? new Tagged("Ok", [new TextDecoder("utf-8", { ignoreBOM: true }).decode(Uint8Array.from(bytes))])
    : new Tagged("Error", [new Tagged("InvalidUtf8", [at])]);
}

/** Where the first character starts that is none in UTF-8, or -1. */
function notUtf8(bytes) {
  for (let at = 0; at < bytes.length;) {
    const first = bytes[at];
    const count = first < 0x80 ? 1 : first < 0xc2 ? 0 : first < 0xe0 ? 2 : first < 0xf0 ? 3 : first < 0xf5 ? 4 : 0;
    // After some, fewer bytes may come second: the rest would write what has a
    // shorter form, half of a character, or none that there is.
    const low = first === 0xe0 ? 0xa0 : first === 0xf0 ? 0x90 : 0x80;
    const high = first === 0xed ? 0xa0 : first === 0xf4 ? 0x90 : 0xc0;
    const isWhole = count === 1 || (count > 1 && bytes[at + 1] >= low && bytes[at + 1] < high &&
      bytes.slice(at + 2, at + count).every((byte) => byte >= 0x80 && byte < 0xc0) && at + count <= bytes.length);
    if (!isWhole) return at;
    at += count;
  }
  return -1;
}

const graphemesOf = (string) =>
  Array.from(new Intl.Segmenter(undefined, { granularity: "grapheme" }).segment(string), ({ segment }) => segment);

// intrinsic string.graphemes/1
export const string_graphemes = (string) => listOf(graphemesOf(string));

// intrinsic string.graphemeCount/1
export const string_graphemeCount = (string) => graphemesOf(string).length;

/** A Binary: a Tagged of a string with one character, below 256, for each byte. */
const binary = (bytes) => new Tagged("Binary", [bytes]);
const contentOf = (value) => value.fields[0];

/** `Just` the text these bytes are in UTF-8, or None where they are none. */
function decoded(bytes) {
  try {
    return just(new TextDecoder("utf-8", { ignoreBOM: true, fatal: true })
      .decode(Uint8Array.from(bytes, (byte) => byte.charCodeAt(0))));
  } catch {
    return atom("None");
  }
}

// intrinsic binary.fromBytes/1
export const binary_fromBytes = (values) =>
  binary(elementsOf(values).map((byte) => {
    if (!(typeof byte === "number" && byte >= 0 && byte < 256)) return fail(`${show(byte)} is not a byte`);
    return String.fromCharCode(byte);
  }).join(""));

// intrinsic binary.bytes/1
export const binary_bytes = (value) => listOf(Array.from(contentOf(value), (each) => each.charCodeAt(0)));

// intrinsic binary.length/1
export const binary_length = (value) => contentOf(value).length;

// intrinsic binary.at/2
export function binary_at(value, index) {
  const byte = contentOf(value).charCodeAt(Number(index));
  return index < 0 || Number.isNaN(byte) ? atom("None") : just(byte);
}

// intrinsic binary.take/2
export const binary_take = (value, count) => binary(contentOf(value).slice(0, Math.max(Number(count), 0)));

// intrinsic binary.drop/2
export const binary_drop = (value, count) => binary(contentOf(value).slice(Math.max(Number(count), 0)));

// intrinsic binary.concat/2
export const binary_concat = (a, b) => binary(contentOf(a) + contentOf(b));

// intrinsic binary.hex/1
export const binary_hex = (value) =>
  Array.from(contentOf(value), (each) => each.charCodeAt(0).toString(16).padStart(2, "0")).join("");

const firstBits = (number) => Math.floor((number - Math.floor(number)) * 2 ** 32);
const primes = [];
for (let n = 2; primes.length < 64; n++) if (primes.every((prime) => n % prime !== 0)) primes.push(n);
// SHA-256 begins with these: of the roots of the first primes, what is after the point.
const shaStart = primes.slice(0, 8).map((prime) => firstBits(Math.sqrt(prime)));
const shaRounds = primes.map((prime) => firstBits(Math.cbrt(prime)));
const turned = (word, by) => (word >>> by) | (word << (32 - by));

// intrinsic digest.sha256/1
/** The browser's own gives a promise, which plain code cannot wait for. */
export function digest_sha256(value) {
  const bytes = typeof value === "string" ? bytesOf(value) : Uint8Array.from(contentOf(value), (each) => each.charCodeAt(0));
  const blocks = new Uint8Array(Math.ceil((bytes.length + 9) / 64) * 64);
  blocks.set(bytes);
  blocks[bytes.length] = 0x80;
  const view = new DataView(blocks.buffer);
  view.setUint32(blocks.length - 8, Math.floor(bytes.length / 2 ** 29));
  view.setUint32(blocks.length - 4, (bytes.length * 8) >>> 0);
  const sums = Uint32Array.from(shaStart);
  const words = new Uint32Array(64);
  for (let block = 0; block < blocks.length; block += 64) {
    for (let i = 0; i < 64; i++) {
      if (i < 16) {
        words[i] = view.getUint32(block + i * 4);
        continue;
      }
      const a = words[i - 15];
      const b = words[i - 2];
      words[i] = words[i - 16] + (turned(a, 7) ^ turned(a, 18) ^ (a >>> 3)) +
        words[i - 7] + (turned(b, 17) ^ turned(b, 19) ^ (b >>> 10));
    }
    let [a, b, c, d, e, f, g, h] = sums;
    for (let i = 0; i < 64; i++) {
      const one = h + (turned(e, 6) ^ turned(e, 11) ^ turned(e, 25)) + ((e & f) ^ (~e & g)) + shaRounds[i] + words[i];
      const two = (turned(a, 2) ^ turned(a, 13) ^ turned(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      [a, b, c, d, e, f, g, h] = [(one + two) | 0, a, b, c, (d + one) | 0, e, f, g];
    }
    [a, b, c, d, e, f, g, h].forEach((word, i) => { sums[i] += word; });
  }
  return Array.from(sums, (word) => word.toString(16).padStart(8, "0")).join("");
}

// intrinsic random.secureBytes/1
export function random_secureBytes(count) {
  let bytes = "";
  // A browser gives at most 65,536 at once.
  for (let left = Number(count); left > 0; left -= 4096) {
    bytes += String.fromCharCode(...crypto.getRandomValues(new Uint8Array(Math.min(left, 4096))));
  }
  return binary(bytes);
}

// intrinsic retry.randomUnit/0
export function retry_randomUnit() {
  const [high, low] = crypto.getRandomValues(new Uint32Array(2));
  return new Float((high * 2 ** 21 + (low >>> 11)) / 2 ** 53);
}

// intrinsic kex.hash/1
/** FNV-1a of what the value looks like, so that equal ones are the same. */
export const kex_hash = (value) =>
  bytesOf(inspect(value)).reduce((hash, byte) => Math.imul(hash ^ byte, 0x01000193) >>> 0, 0x811c9dc5);

// intrinsic binary.fromHex/1
export function binary_fromHex(text) {
  if (typeof text !== "string" || !/^([0-9a-f]{2})*$/.test(text)) return atom("None");
  return just(binary(text.replace(/../g, (pair) => String.fromCharCode(parseInt(pair, 16)))));
}

// intrinsic binary.base64/1
export const binary_base64 = (value) => btoa(contentOf(value));

// intrinsic binary.fromBase64/1
export function binary_fromBase64(text) {
  if (typeof text !== "string" || !/^[A-Za-z0-9+/]*={0,2}$/.test(text) || text.length % 4 !== 0) return atom("None");
  const bytes = atob(text);
  // Bits left over at its end are to be zero.
  return btoa(bytes) === text ? just(binary(bytes)) : atom("None");
}

// intrinsic binary.render/1
export const binary_render = (value) => `#Binary<${contentOf(value).length} bytes>`;

// ── Feeds and streams ───────────────────────────────────────────────────────

/** Reading it moves it on. `source` has the next element, or undefined at the end. */
class Feed extends Tagged {
  /** @param {() => Value | undefined} source */
  constructor(source) {
    super("Feed", [source]);
    this.source = source;
    this.maker = running;
    this.isSpent = false;
  }

  /** It ends with the process that made it. */
  get spent() {
    return this.isSpent || (this.maker?.hasEnded ?? false);
  }

  /** @returns {Value | undefined} */
  next() {
    const element = this.spent ? undefined : this.source();
    if (element === undefined) this.isSpent = true;
    return element;
  }
}

/** `source` has the first element and the stream after it, or undefined at the end; it is asked once. */
class Stream extends Tagged {
  /** @param {() => [Value, Stream] | undefined} source */
  constructor(source) {
    super("Stream", [source]);
    this.source = source;
    this.isKnown = false;
    /** @type {[Value, Stream] | undefined} */
    this.parts = undefined;
  }

  split() {
    if (!this.isKnown) {
      this.parts = this.source();
      this.isKnown = true;
    }
    return this.parts;
  }
}

// intrinsic feed.empty/0
export const feed_empty = () => new Feed(() => undefined);

// intrinsic feed.elements/1
export function feed_elements(list) {
  let rest = asList(list);
  return new Feed(() => {
    if (!(rest instanceof Cons)) return undefined;
    const { head } = rest;
    rest = rest.tail;
    return head;
  });
}

// intrinsic feed.pull/1
export function feed_pull(feed) {
  const element = feed.next();
  return element === undefined ? atom("None") : just(element);
}

// intrinsic feed.spent?/1
export const feed_spent_ = (feed) => feed.spent;

// intrinsic feed.take/2
export function feed_take(feed, count) {
  const taken = [];
  while (taken.length < count) {
    const element = feed.next();
    if (element === undefined) break;
    taken.push(element);
  }
  return listOf(taken);
}

// intrinsic feed.drop/2
export function feed_drop(feed, count) {
  for (let left = count; left > 0 && feed.next() !== undefined; left--);
  return feed;
}

// intrinsic feed.map/2
export const feed_map = (feed, block) =>
  new Feed(() => {
    const element = feed.next();
    return element === undefined ? undefined : apply(block, element);
  });

// intrinsic feed.filter/2
export const feed_filter = (feed, block) =>
  new Feed(() => {
    let element = feed.next();
    while (element !== undefined && !isTruthy(apply(block, element))) element = feed.next();
    return element;
  });

// intrinsic feed.each/2
export function feed_each(feed, block) {
  for (let element = feed.next(); element !== undefined; element = feed.next()) apply(block, element);
  return voidValue;
}

// blocks feed.each/2
export function* feed_each$waiting(feed, block) {
  for (let element = feed.next(); element !== undefined; element = feed.next()) yield* apply$waiting(block, element);
  return voidValue;
}

// intrinsic feed.collect/1
export const feed_collect = (feed) => feed_take(feed, Infinity);

// intrinsic feed.toStream/1
export const feed_toStream = (feed) =>
  new Stream(() => {
    const element = feed.next();
    return element === undefined ? undefined : [element, feed_toStream(feed)];
  });

// intrinsic stream.empty/0
export const stream_empty = () => new Stream(() => undefined);

const generatedBy = (valueOf, block) =>
  new Stream(() => {
    const value = valueOf();
    return [value, generatedBy(() => apply(block, value), block)];
  });

// intrinsic stream.generate/2
export const stream_generate = (first, block) => generatedBy(() => first, block);

// intrinsic stream.take/2
export function stream_take(stream, count) {
  const taken = [];
  while (taken.length < count) {
    const parts = stream.split();
    if (!parts) break;
    taken.push(parts[0]);
    stream = parts[1];
  }
  return listOf(taken);
}

// intrinsic stream.drop/2
export function stream_drop(stream, count) {
  for (let left = count; left > 0; left--) {
    const parts = stream.split();
    if (!parts) break;
    stream = parts[1];
  }
  return stream;
}

// intrinsic stream.map/2
export const stream_map = (stream, block) =>
  new Stream(() => {
    const parts = stream.split();
    return parts && [apply(block, parts[0]), stream_map(parts[1], block)];
  });

// intrinsic stream.filter/2
export const stream_filter = (stream, block) =>
  new Stream(() => {
    let parts = stream.split();
    while (parts && !isTruthy(apply(block, parts[0]))) parts = parts[1].split();
    return parts && [parts[0], stream_filter(parts[1], block)];
  });

// intrinsic stream.each/2
export function stream_each(stream, block) {
  for (let parts = stream.split(); parts; parts = parts[1].split()) apply(block, parts[0]);
  return voidValue;
}

// blocks stream.each/2
export function* stream_each$waiting(stream, block) {
  for (let parts = stream.split(); parts; parts = parts[1].split()) yield* apply$waiting(block, parts[0]);
  return voidValue;
}

// intrinsic stream.toFeed/1
export function stream_toFeed(stream) {
  let rest = stream;
  return new Feed(() => {
    const parts = rest.split();
    if (!parts) return undefined;
    rest = parts[1];
    return parts[0];
  });
}

// ── Regular expressions ─────────────────────────────────────────────────────
//
// A pattern is PCRE's, as on the other backends, and JavaScript's own differ:
// `\d` is ASCII there, `$` is not before a final newline, a group in a loop is
// forgotten. So a pattern is read and written again as one of JavaScript's that
// means the same; what has no such is refused when it is compiled.

/** Why a pattern is none, and at which of its UTF-16 units. */
class Mistake extends Error {
  /** @param {string} message @param {number} at */
  constructor(message, at) {
    super(message);
    this.at = at;
  }
}

// What is in `\w`, `\s`, `\h` and `\v`, and what is not, between `[` and `]`.
const wordSet = "\\p{L}\\p{N}\\p{Mn}\\p{Pc}";
const notWordSet = "\\p{Mc}\\p{Me}\\p{Pd}\\p{Ps}\\p{Pe}\\p{Pi}\\p{Pf}\\p{Po}\\p{S}\\p{Z}\\p{C}";
const spaceSet = "\\t-\\r \\x85\\xa0\\u1680\\u180e\\u2000-\\u200a\\u2028\\u2029\\u202f\\u205f\\u3000";
const notSpaceSet =
  "\\0-\\x08\\x0e-\\x1f!-\\x84\\x86-\\x9f\\xa1-\\u167f\\u1681-\\u180d\\u180f-\\u1fff\\u200b-\\u2027\\u202a-\\u202e" +
  "\\u2030-\\u205e\\u2060-\\u2fff\\u3001-\\u{10ffff}";
const blankSet = "\\t \\xa0\\u1680\\u180e\\u2000-\\u200a\\u202f\\u205f\\u3000";
const lineSet = "\\n-\\r\\x85\\u2028\\u2029";

const sets = new Map([
  ["d", "\\p{Nd}"],
  ["D", "\\P{Nd}"],
  ["w", wordSet],
  ["W", notWordSet],
  ["s", spaceSet],
  ["S", notSpaceSet],
  ["h", blankSet],
  ["v", lineSet],
]);

// `[:alpha:]`.
const namedSets = new Map([
  ["alpha", "\\p{L}"],
  ["lower", "\\p{Ll}"],
  ["upper", "\\p{Lu}"],
  ["alnum", "\\p{L}\\p{N}"],
  ["digit", "\\p{Nd}"],
  ["space", spaceSet],
  ["blank", blankSet],
  ["word", wordSet],
  ["xdigit", "0-9A-Fa-f"],
]);

const controls = new Map([
  ["a", 7],
  ["e", 27],
  ["f", 12],
  ["n", 10],
  ["r", 13],
  ["t", 9],
]);

const categories = /^(?:C[cfnos]?|L[lmotu]?|M[cen]?|N[dlo]?|P[cdefios]?|S[ckmo]?|Z[lps]?)$/;

/** One character of a pattern's, by its code point. @param {number} code */
const literal = (code) => {
  const text = String.fromCodePoint(code);
  return /^[\p{L}\p{N} _]$/u.test(text) ? text : `\\u{${code.toString(16)}}`;
};

/** What a part of a pattern is: how it is written, whether it may match "", and its groups. */
const part = (text, mayBeEmpty = false, groups = []) => ({ text, mayBeEmpty, groups });

/** Reads a pattern of PCRE's and writes JavaScript's. */
class PatternReader {
  /** @param {string} source @param {boolean} ascii whether it is for a text that is all ASCII */
  constructor(source, ascii) {
    this.source = source;
    this.ascii = ascii;
    this.at = 0;
    this.groups = 0;
    /** @type {[string, number][]} */
    this.names = [];
    /** The groups that are surely set where it reads. @type {Set<number>} */
    this.sure = new Set();
    this.ignoreCase = false;
    this.options = { m: false, s: false, x: false };
  }

  /** @returns {RegExp} */
  read() {
    // PCRE's options for all of it.
    const start = /^\(\?([imsx]+)\)/.exec(this.source);
    if (start && start[1].includes("i")) this.ignoreCase = true;
    const whole = this.alternatives();
    if (this.at < this.source.length) this.wrong("unmatched closing parenthesis", this.at + 1);
    try {
      return new RegExp(whole.text, this.ignoreCase ? "giu" : "gu");
    } catch {
      return this.refuse("this pattern", 0);
    }
  }

  wrong(message, at = this.at) {
    throw new Mistake(message, at);
  }

  refuse(what, at = this.at) {
    throw new Mistake(`${what} cannot be used in a browser`, at);
  }

  peek(text) {
    return this.source.startsWith(text, this.at);
  }

  take(text) {
    if (!this.peek(text)) return false;
    this.at += text.length;
    return true;
  }

  /** What `pattern`, a sticky RegExp, matches here. */
  takeMatch(pattern) {
    pattern.lastIndex = this.at;
    const found = pattern.exec(this.source);
    if (found) this.at += found[0].length;
    return found;
  }

  next() {
    const code = /** @type {number} */ (this.source.codePointAt(this.at));
    this.at += code > 0xffff ? 2 : 1;
    return code;
  }

  alternatives() {
    const outer = { ...this.options };
    const all = [this.sequence()];
    while (this.take("|")) all.push(this.sequence());
    this.options = outer;
    // Of several, one's groups may be unset after it.
    const groups = all.flatMap((each) => each.groups);
    return part(
      all.map((each) => each.text).join("|"),
      all.some((each) => each.mayBeEmpty),
      all.length > 1 ? groups.map((group) => ({ ...group, sure: false })) : groups,
    );
  }

  sequence() {
    const all = [];
    // A group that is surely set by now may be referred to.
    const outer = this.sure;
    this.sure = new Set(outer);
    while (this.at < this.source.length && !this.peek("|") && !this.peek(")")) {
      const item = this.repeated();
      for (const group of item.groups) if (group.sure) this.sure.add(group.number);
      all.push(item);
    }
    this.sure = outer;
    return part(
      all.map((each) => each.text).join(""),
      all.every((each) => each.mayBeEmpty),
      all.flatMap((each) => each.groups),
    );
  }

  skipExtended() {
    while (this.options.x && this.takeMatch(/[\t-\r \x85\u200e\u200f\u2028\u2029]+|#[^\n]*\n?/y));
  }

  repeated() {
    this.skipExtended();
    if (this.at >= this.source.length || this.peek("|") || this.peek(")")) return part("", true);
    const at = this.at;
    const item = this.item();
    this.skipExtended();
    const sign = this.takeMatch(/[*+?]|\{\s*(\d+)\s*(?:(,)\s*(\d*)\s*)?\}|\{\s*,\s*(\d+)\s*\}/y);
    if (!sign) return item;
    if (item.look) this.refuse("a repeated look around", at);
    if (item.fixed) this.wrong("quantifier does not follow a repeatable item");
    const [written, low, comma, high, only] = sign;
    const least = written === "+" ? 1 : Number(low ?? 0);
    const most =
      written === "?" ? 1 : written === "*" || written === "+" ? Infinity : Number((comma ? high || Infinity : only ?? low));
    if (least > 65535 || (most !== Infinity && most > 65535)) this.wrong("number too big in {} quantifier", this.at - 1);
    if (least > most) this.wrong("numbers out of order in {} quantifier", this.at - 1);
    if (this.peek("+")) this.refuse("a quantifier that gives nothing back");
    const lazy = this.take("?") ? "?" : "";
    this.skipExtended();
    if (this.takeMatch(/[*+?]/y)) this.wrong("quantifier does not follow a repeatable item");
    // JavaScript does not repeat what matched nothing, and PCRE does, once.
    if (item.mayBeEmpty && least < most) this.refuse("a repeated part that may be empty", at);
    // JavaScript forgets the groups of the round before.
    if (most > 1 && item.groups.some((group) => !group.sure)) {
      this.refuse("a repeated part with a group that not each round sets", at);
    }
    const times = written.startsWith("{") ? `{${least}${least === most ? "" : `,${most === Infinity ? "" : most}`}}` : written;
    return part(
      item.text + times + lazy,
      item.mayBeEmpty || least === 0,
      least > 0 ? item.groups : item.groups.map((group) => ({ ...group, sure: false })),
    );
  }

  item() {
    const at = this.at;
    if (this.take("(")) return this.group(at);
    if (this.take("[")) return part(this.characterClass(at));
    if (this.take("\\")) return this.escape(at);
    if (this.take(".")) return part(this.options.s ? "[^]" : "[^\\n]");
    if (this.take("^")) return this.fixed(this.options.m ? "(?:^|(?<=\\n)(?=[^]))" : "^");
    if (this.take("$")) return this.fixed(this.options.m ? "(?=\\n|$)" : "(?=\\n?$)");
    if (this.takeMatch(/[*+?]/y)) this.wrong("quantifier does not follow a repeatable item");
    return part(literal(this.next()));
  }

  /** What matches a place and no character, which is not repeated. */
  fixed(text) {
    return { ...part(text, true), fixed: true };
  }

  group(at) {
    if (this.peek("*")) this.refuse("a pattern with a verb", at);
    if (!this.take("?")) return this.capture(at);
    if (this.take("#")) {
      const end = this.source.indexOf(")", this.at);
      if (end < 0) this.wrong("missing ) after (?# comment", this.source.length);
      this.at = end + 1;
      return part("", true);
    }
    const name = this.takeMatch(/P?<([\p{L}\p{Nd}_]+)>|'([\p{L}\p{Nd}_]+)'/uy);
    if (name) {
      if (/^\p{Nd}/u.test(name[1] ?? name[2])) {
        this.wrong("subpattern name must start with a non-digit", at + name[0].search(/\p{Nd}/u) + 3);
      }
      return this.capture(at, name[1] ?? name[2]);
    }
    for (const start of [":", "=", "!", "<=", "<!"]) {
      if (!this.take(start)) continue;
      const inside = this.inside(`(?${start}`);
      if (start === ":") return inside;
      if (start.startsWith("<") && inside.groups.length > 0) this.refuse("a group in a look behind", at);
      const groups = start.endsWith("!") ? inside.groups.map((group) => ({ ...group, sure: false })) : inside.groups;
      return { ...part(inside.text, true, groups), fixed: true, look: true };
    }
    const options = this.takeMatch(/([imsx]*)(?:-([imsx]*))?([:)])/y);
    if (!options) return this.refuse("this kind of group", at);
    const [, on, off = "", end] = options;
    // Only for the whole pattern: older browsers know no other.
    if ((on.includes("i") && !(at === 0 && end === ")")) || (off.includes("i") && this.ignoreCase)) {
      this.refuse("ignoring case in a part of a pattern", at);
    }
    const outer = this.options;
    const has = (letter) => (outer[letter] || on.includes(letter)) && !off.includes(letter);
    this.options = { m: has("m"), s: has("s"), x: has("x") };
    // Without a `:`, for the rest of the group around it, which takes them back.
    if (end === ")") return part("", true);
    const inside = this.inside("(?:");
    this.options = outer;
    return inside;
  }

  capture(at, name) {
    const number = ++this.groups;
    if (name !== undefined) {
      if (this.names.some(([other]) => other === name)) this.wrong("two named subpatterns have the same name (PCRE2_DUPNAMES not set)");
      this.names.push([name, number]);
    }
    const inside = this.inside("(");
    return part(inside.text, inside.mayBeEmpty, [...inside.groups, { number, sure: true }]);
  }

  inside(start) {
    const inner = this.alternatives();
    if (!this.take(")")) this.wrong("missing closing parenthesis");
    return part(`${start}${inner.text})`, inner.mayBeEmpty, inner.groups);
  }

  escape(at) {
    if (this.at >= this.source.length) this.wrong("\\ at end of pattern");
    if (this.take("Q")) {
      const end = this.source.indexOf("\\E", this.at);
      const text = this.source.slice(this.at, end < 0 ? undefined : end);
      this.at = end < 0 ? this.source.length : end + 2;
      // A quantifier after it is for its last character.
      const all = Array.from(text, (each) => literal(/** @type {number} */ (each.codePointAt(0))));
      if (all.length > 1 && /^[*+?{]/.test(this.source.slice(this.at))) this.refuse("a quantifier after \\E", at);
      return part(all.join(""), all.length === 0);
    }
    if (this.take("E")) return part("", true);
    const word = `[${this.ascii ? "\\w" : wordSet}]`;
    if (this.take("b")) return this.fixed(this.ascii ? "\\b" : `(?:(?<=${word})(?!${word})|(?<!${word})(?=${word}))`);
    if (this.take("B")) return this.fixed(this.ascii ? "\\B" : `(?:(?<=${word})(?=${word})|(?<!${word})(?!${word}))`);
    if (this.take("A")) return this.fixed("^");
    if (this.take("z")) return this.fixed("$");
    if (this.take("Z")) return this.fixed("(?=\\n?$)");
    if (this.take("N") && !this.peek("{")) return part("[^\\n]");
    if (this.take("R")) return part(`(?:\\r\\n|(?!\\r\\n)[${lineSet}])`);
    if (this.take("H")) return part(`[^${blankSet}]`);
    if (this.take("V")) return part(`[^${lineSet}]`);
    const number = this.takeMatch(/([1-9])(?!\d)|g\{?([1-9])(?!\d)\}?/y);
    if (number) return this.reference(Number(number[1] ?? number[2]), at);
    const name = this.takeMatch(/k(?:<(\w+)>|'(\w+)'|\{(\w+)\})/y);
    if (name) {
      const wanted = name[1] ?? name[2] ?? name[3];
      const found = this.names.find(([each]) => each === wanted);
      return found ? this.reference(found[1], at) : this.refuse("a group named before it is written", at);
    }
    const set = this.escapedSet(at);
    if (set !== undefined) return part(`[${set}]`);
    return part(literal(this.escapedCharacter(at, false)));
  }

  /** PCRE matches no group that is unset, and JavaScript matches "". */
  reference(number, at) {
    if (!this.sure.has(number)) this.refuse("a reference to a group that may be unset", at);
    return part(`(?:\\${number})`, true);
  }

  /** A set of characters by its letter or its property, as it is between `[` and `]`. */
  escapedSet(at) {
    const letter = this.source[this.at];
    const known = sets.get(letter);
    if (known !== undefined) {
      this.at++;
      return known;
    }
    if (letter !== "p" && letter !== "P") return undefined;
    const property = this.takeMatch(/[pP](?:\{(\^?)([\w& ]+)\}|([A-Z]))/y);
    if (!property) return this.wrong("malformed \\P or \\p sequence", at);
    const [, not, named, one] = property;
    const category = named ?? one;
    if (!categories.test(category)) this.refuse(`\\p{${category}}`, at);
    return `\\${(letter === "P") !== (not === "^") ? "P" : "p"}{${category}}`;
  }

  /** The code point of a character after `\`. @returns {number} */
  escapedCharacter(at, inClass) {
    const hex = this.takeMatch(/x(?:\{\s*([0-9A-Fa-f]+)\s*\}|([0-9A-Fa-f]{2}))/y);
    if (hex) {
      const code = parseInt(hex[1] ?? hex[2], 16);
      if (code > 0x10ffff) this.wrong("character code point value in \\x{} or \\o{} is too large", this.at - 1);
      return code;
    }
    const code = this.next();
    const character = String.fromCodePoint(code);
    const control = controls.get(character) ?? (inClass && character === "b" ? 8 : undefined);
    if (control !== undefined) return control;
    if (character === "0" && !/^[0-7]/.test(this.source.slice(this.at))) return 0;
    if (/^[ijmqyFIJMOTY]$/.test(character)) this.wrong("unrecognized character follows \\");
    if (/^[A-Za-z0-9]$/.test(character)) this.refuse(`\\${character}`, at);
    return code;
  }

  characterClass(at) {
    const start = this.take("^") ? "[^" : "[";
    let items = "";
    let first = true;
    for (;;) {
      if (this.at >= this.source.length) this.wrong("missing terminating ] for character class");
      if (!first && this.take("]")) return `${start}${items}]`;
      first = false;
      const low = this.classItem();
      // `-` is itself before the end.
      if (!this.peek("-") || this.peek("-]") || this.at + 1 >= this.source.length) {
        items += typeof low === "number" ? literal(low) : low;
        continue;
      }
      this.at++;
      const high = this.classItem();
      if (typeof low !== "number" || typeof high !== "number") this.wrong("invalid range in character class");
      if (low > high) this.wrong("range out of order in character class");
      items += `${literal(low)}-${literal(high)}`;
    }
  }

  /** A code point, or a set. @returns {number | string} */
  classItem() {
    const at = this.at;
    if (this.peek("[:") || this.peek("[.") || this.peek("[=")) {
      const named = this.takeMatch(/\[:(\^?)(\w+):\]/y);
      if (named) {
        const set = namedSets.get(named[2]);
        if (named[1] || set === undefined) this.refuse(named[0], at);
        return set;
      }
    }
    if (!this.take("\\")) return this.next();
    if (this.peek("Q") || this.peek("E")) this.refuse("\\Q in a character class", at);
    if (this.at >= this.source.length) this.wrong("\\ at end of pattern");
    return this.escapedSet(at) ?? this.escapedCharacter(at, true);
  }
}

/** @type {Map<string, {re: RegExp, names: [string, number][]}>} */
const patterns = new Map();

/**
 * A pattern made for a text that is all ASCII or not: the first needs less of
 * older browsers, and is faster. Throws a Mistake.
 * @param {string} source @param {boolean} ascii
 */
function compiled(source, ascii) {
  const key = (ascii ? "a" : "u") + source;
  let found = patterns.get(key);
  if (found === undefined) {
    const reader = new PatternReader(source, ascii);
    found = { re: reader.read(), names: reader.names };
    patterns.set(key, found);
  }
  return found;
}

/** The Mistake in a pattern, or undefined. @param {string} source @param {boolean} ascii */
function mistakeIn(source, ascii = true) {
  try {
    compiled(source, ascii);
    return undefined;
  } catch (caught) {
    if (caught instanceof Mistake) return caught;
    throw caught;
  }
}

const regexOf = (source) => new Tagged("Regex.Regex", [source]);

/** Whether `at` is between the halves of a character, where V8 finds empty matches. */
const isInside = (text, at) => /^[\ud800-\udbff][\udc00-\udfff]$/.test(text.slice(Math.max(at - 1, 0), at + 1));

/** Each match of a Regex in `subject`, from left to right; after an empty one, a character on. */
function* matchesOf(regex, subject) {
  const source = textOf(regex.fields[0]);
  if (mistakeIn(source)) return;
  const ascii = /^[\0-\x7f]*$/.test(subject);
  // An older browser may lack what only other texts need.
  const mistake = mistakeIn(source, ascii);
  if (mistake) fail(`regex \`${source}\`: ${mistake.message}`);
  const pattern = compiled(source, ascii);
  let from = 0;
  let characters = 0;
  let counted = 0;
  while (from <= subject.length) {
    // Set each time: a block may use the same pattern.
    pattern.re.lastIndex = from;
    const found = pattern.re.exec(subject);
    if (!found) return;
    const start = found.index;
    if (isInside(subject, start)) {
      from = start + 1;
      continue;
    }
    const end = start + found[0].length;
    yield {
      found,
      start,
      end,
      /** It as a `Match`: a group that took no part is not in its captures. */
      value() {
        let captures = emptyMap;
        found.forEach((text, number) => {
          if (text !== undefined) captures = map_put(captures, number, text);
        });
        for (const [name, number] of pattern.names) {
          if (found[number] !== undefined) captures = map_put(captures, atom(name), found[number]);
        }
        characters += string_count(subject.slice(counted, start));
        counted = start;
        return new Tagged("Regex.Match", [captures, characters]);
      },
    };
    from = end > start ? end : end + (/** @type {number} */ (subject.codePointAt(end)) > 0xffff ? 2 : 1);
  }
}

// intrinsic regex.quote/1
export const regex_quote = (string) => textOf(string).replace(/[^\w\x80-\uffff]/g, "\\$&");

// intrinsic regex.compile/1
export function regex_compile(source) {
  const mistake = mistakeIn(textOf(source));
  if (!mistake) return new Tagged("Ok", [regexOf(source)]);
  const position = string_count(source.slice(0, mistake.at));
  return new Tagged("Error", [new Tagged("Regex.RegexError", [source, position, mistake.message])]);
}

// intrinsic regex.tag/2
/** What is written between the values is the pattern's, and they only text. */
export function regex_tag(written, values) {
  const between = elementsOf(values);
  const source = elementsOf(written)
    .map((text, at) => text + (at < between.length ? regex_quote(show(between[at])) : ""))
    .join("");
  const mistake = mistakeIn(source);
  return mistake ? fail(`invalid regex \`${source}\`: ${mistake.message}`) : regexOf(source);
}

// intrinsic regex.validate/1
/** None, or the byte where it is wrong and why. */
export function regex_validate(source) {
  const mistake = mistakeIn(textOf(source));
  return mistake ? just([bytesOf(source.slice(0, mistake.at)).length, mistake.message]) : atom("None");
}

// intrinsic regex.matches/2
export function regex_matches(subject, regex) {
  for (const match of matchesOf(regex, textOf(subject))) return just(match.value());
  return atom("None");
}

// intrinsic regex.matches?/2
export const regex_matches_ = (subject, regex) => !matchesOf(regex, textOf(subject)).next().done;

// intrinsic regex.scan/2
export const regex_scan = (subject, regex) =>
  listOf(Array.from(matchesOf(regex, textOf(subject)), (match) => match.value()));

// intrinsic regex.replace/3
export const regex_replace_3 = (subject, regex, by) => regex_replace_4(subject, regex, by, 0);

// intrinsic regex.replace/4
/** At most `limit` of them if that is above zero, by a text or what a block gives. */
export function regex_replace_4(subject, regex, by, limit) {
  const text = textOf(subject);
  let out = "";
  let copied = 0;
  let count = 0;
  for (const match of matchesOf(regex, text)) {
    out += text.slice(copied, match.start) + (typeof by === "string" ? by : show(apply(by, match.value())));
    copied = match.end;
    if (++count === Number(limit)) break;
  }
  return out + text.slice(copied);
}

/**
 * The fields between the matches, with the groups of each match after the field
 * before it; at most `most` if that is above zero.
 */
function splitBy(regex, subject, most, trim) {
  const fields = [];
  const keep = (field) => {
    if (field !== "" || !trim) fields.push(field);
  };
  let from = 0;
  for (const { found, start, end } of matchesOf(regex, subject)) {
    if (most > 0 && fields.length >= most - 1) break;
    // An empty match next to the last one, or at the end, separates nothing.
    if (start === end && (start === from || start === subject.length)) continue;
    keep(subject.slice(from, start));
    for (const group of found.slice(1)) if (group !== undefined) keep(group);
    from = end;
  }
  keep(subject.slice(from));
  return listOf(fields);
}

// intrinsic regex.split/3
export const regex_split = (subject, separator, limit) => string_split_4(subject, separator, limit, false);

// ── Time ────────────────────────────────────────────────────────────────────

// intrinsic time.nowNanos/0
export const time_nowNanos = () => normal(BigInt(Date.now()) * 1000000n);

// intrinsic time.monotonicNanos/0
export const time_monotonicNanos = () => normal(BigInt(Math.round(performance.now() * 1000)) * 1000n);

// intrinsic time.localOffset/1
/** Seconds east of UTC at that second; UTC before 1902, as on BEAM. */
export function time_localOffset(seconds) {
  if (seconds < -2145916800) return 0;
  const minutes = new Date(Number(seconds) * 1000).getTimezoneOffset();
  return Number.isNaN(minutes) ? 0 : Math.round(minutes * -60) + 0;
}

// ── Conversions ─────────────────────────────────────────────────────────────

/** The digit a character stands for, 99 for one that is none. */
const digitOf = (character) => {
  const digit = /^[0-9a-z]$/i.test(character) ? parseInt(character, 36) : NaN;
  return Number.isNaN(digit) ? 99 : digit;
};

const isRadix = (radix) => isInteger(radix) && radix >= 2 && radix <= 36;

/** The Integer that `text` writes with digits alone, or `None`. */
function integerOf(text, radix) {
  const digits = text.replace(/^-/, "");
  if (digits === "" || ![...digits].every((each) => digitOf(each) < radix)) return atom("None");
  let number = 0n;
  if (radix === 10) number = BigInt(digits);
  else for (const each of digits) number = number * BigInt(radix) + BigInt(digitOf(each));
  return just(normal(text.startsWith("-") ? -number : number));
}

/** Without a plus sign before a number. */
const unsigned = (text) => (/^\+[^+-]/.test(text) ? text.slice(1) : text);

// intrinsic integer.fromDigits/2
export const integer_fromDigits = (text, radix) =>
  typeof text === "string" && isRadix(radix) ? integerOf(text, radix) : atom("None");

// intrinsic float.scaleUnit/3
/** The place between two Floats, both of them included, that `unit` is from 0 to 1. */
export function float_scaleUnit(low, high, unit) {
  if (!(low instanceof Float && high instanceof Float && low.value <= high.value)) {
    return fail("Random.float: bounds must be finite and ascending");
  }
  const place = low.value * (1 - unit.value) + high.value * unit.value;
  return new Float(Math.min(Math.max(place, low.value), high.value));
}

// intrinsic float.fromDigits/1
export function float_fromDigits(text) {
  if (typeof text !== "string" || !/^-?[0-9]+(\.[0-9]+)?([eE][+-]?[0-9]+)?$/.test(text)) return atom("None");
  const number = Number(text);
  return Number.isFinite(number) ? just(new Float(number)) : atom("None");
}

function toFloat(value) {
  if (typeof value === "string") return float_fromDigits(unsigned(value));
  if (!isNumber(value)) return atom("None");
  const number = nearestFloat(value);
  return Number.isFinite(number) ? just(new Float(number)) : atom("None");
}

function toInteger(value) {
  if (isChar(value)) return just(value.fields[0]);
  if (typeof value === "string") return integerOf(unsigned(value), 10);
  return isNumber(value) ? just(number_toInteger(value)) : atom("None");
}

/** The bits of the Integers of a size, and whether they have a sign. */
const sized = new Map([
  ["Byte", [8, false]], ["UInt8", [8, false]], ["UInt16", [16, false]], ["UInt32", [32, false]],
  ["UInt64", [64, false]], ["Int8", [8, true]], ["Int16", [16, true]], ["Int32", [32, true]],
  ["Int64", [64, true]],
]);

/** The name of a type: of a value of `Type`, or an atom, as a type is written. */
const typeNamed = (type) => (isTagged(type, "Type", 3) ? type.fields[0] : type instanceof Atom ? type.name : "");

// intrinsic fun.convertTo/2
/** A value as one of the type, which `type` is a value of, or `None`. */
export function fun_convertTo_2(value, type) {
  const name = typeNamed(type);
  if (sized.has(name)) {
    const [bits, signed] = sized.get(name);
    if (!isInteger(value)) return atom("None");
    const number = BigInt(value);
    return (signed ? BigInt.asIntN(bits, number) : BigInt.asUintN(bits, number)) === number ? just(value) : atom("None");
  }
  switch (name) {
    case "String":
      if (isTagged(value, "Binary", 1)) return decoded(contentOf(value));
      return just(value instanceof Atom && typeName(value) === "Atom" ? value.name : show(value));
    case "Integer": return toInteger(value);
    case "Float": return toFloat(value);
    case "Bool": return typeof value === "boolean" ? just(value) : atom("None");
    case "List":
      if (isList(value)) return just(value);
      if (isTagged(value, "Range", 2) || isTagged(value, "Range", 3)) return just(range_items(value));
      return Array.isArray(value) ? just(listOf(value)) : atom("None");
    case "Atom":
      if (typeof value === "string") return atoms.has(value) ? just(atoms.get(value)) : atom("None");
      return typeName(value) === "Atom" ? just(value) : atom("None");
    case "Map": case "Tuple": case "Char": case "Function": case "Range": case "Optional": case "Result":
      return atom("None");
    case "Binary":
      if (typeof value === "string") return just(binary(Array.from(bytesOf(value), (byte) => String.fromCharCode(byte)).join("")));
      return isTagged(value, "Binary", 1) ? just(value) : atom("None");
    default:
      if ([...shapes.values()].some((shape) => shape.owner === name)) return atom("None");
      return fail(`a value cannot be converted to the type ${name} yet`);
  }
}

// intrinsic fun.convertTo/3
/** Between an Integer and a String of its digits in a base. */
export function fun_convertTo_3(value, type, radix) {
  const name = typeNamed(type);
  if (!isRadix(radix)) return atom("None");
  if (name === "String" && isInteger(value)) return just(value.toString(Number(radix)));
  if (name === "Integer" && typeof value === "string") return integerOf(unsigned(value), radix);
  return atom("None");
}

// intrinsic io.inspect_plain/1
export const io_inspect_plain = inspect;

// intrinsic kex.inspect/2
export const kex_inspect = (value, _colors) => inspect(value);

// intrinsic prelude.inspectValue/2
export const prelude_inspectValue = kex_inspect;

// intrinsic console.enabled?/0
/** Whether styles are written: as the environment says, else to a terminal. A page has neither. */
export function console_enabled_() {
  const env = globalThis.process?.env ?? {};
  if (env.NO_COLOR) return false;
  if (env.KEX_COLORS === "0" || env.KEX_COLORS === "1") return env.KEX_COLORS === "1";
  return (env.FORCE_COLOR && env.FORCE_COLOR !== "0") || globalThis.process?.stdout?.isTTY === true;
}

const styled = (code) => (console_enabled_() ? code : "");

// intrinsic console.Reset/0
export const console_Reset = () => styled("\x1b[0m");

// intrinsic console.Bold/0
export const console_Bold = () => styled("\x1b[1m");

// intrinsic console.Dim/0
export const console_Dim = () => styled("\x1b[2m");

// intrinsic console.Italic/0
export const console_Italic = () => styled("\x1b[3m");

// intrinsic console.Underline/0
export const console_Underline = () => styled("\x1b[4m");

// intrinsic console.Blink/0
export const console_Blink = () => styled("\x1b[5m");

// intrinsic console.Reverse/0
export const console_Reverse = () => styled("\x1b[7m");

// intrinsic console.Hidden/0
export const console_Hidden = () => styled("\x1b[8m");

// intrinsic console.Strikethrough/0
export const console_Strikethrough = () => styled("\x1b[9m");

// intrinsic console.Red/0
export const console_Red = () => styled("\x1b[31m");

// intrinsic console.Green/0
export const console_Green = () => styled("\x1b[32m");

// intrinsic console.Yellow/0
export const console_Yellow = () => styled("\x1b[33m");

// intrinsic console.Blue/0
export const console_Blue = () => styled("\x1b[34m");

// intrinsic console.Magenta/0
export const console_Magenta = () => styled("\x1b[35m");

// intrinsic console.Cyan/0
export const console_Cyan = () => styled("\x1b[36m");

// intrinsic console.White/0
export const console_White = () => styled("\x1b[37m");

// intrinsic console.Gray/0
export const console_Gray = () => styled("\x1b[90m");

// intrinsic console.Purple/0
export const console_Purple = () => styled("\x1b[95m");

// intrinsic console.Clear/0
export const console_Clear = () => styled("\x1b[2J\x1b[H");

// intrinsic console.Home/0
export const console_Home = () => styled("\x1b[H");

// intrinsic console.ClearLine/0
export const console_ClearLine = () => styled("\x1b[2K\r");

// intrinsic console.colorize/2
export const console_colorize = (text, color) => (console_enabled_() ? color + text + console_Reset() : text);

/** The types of a list's elements, each once: `String | Integer`. */
function elementTypes(list) {
  // One is `Optional` where another shows of what: `Optional<Integer>`.
  const names = new Map();
  for (let rest = list; rest instanceof Cons; rest = rest.tail) {
    const name = typeName(rest.head);
    const base = name.split("<")[0];
    if (!names.has(base) || !names.get(base).includes("<")) names.set(base, name);
  }
  return names.size === 0 ? "?" : [...names.values()].join(" | ");
}

/** A value's type, as far as the value shows it. @param {Value} value @returns {string} */
function typeName(value) {
  if (isInteger(value)) return "Integer";
  if (value instanceof Float) return "Float";
  if (typeof value === "string") return "String";
  if (typeof value === "boolean") return "Bool";
  if (typeof value === "function") return "Any";
  if (Array.isArray(value)) return "Tuple";
  if (isList(value)) return `[${elementTypes(value)}]`;
  if (value === voidValue) return "Void";
  if (isMap(value)) return "Map";
  if (value === atom("None")) return "Optional";
  const shape = results.has(value.tag) || isChar(value) ? undefined : shapeOf(value);
  if (shape) return shape.type;
  if (value instanceof Atom) return orderings.has(value.name) ? "Ordering" : "Atom";
  switch (value.tag) {
    case "Range": return "Range";
    case "Char": return "Char";
    case "Binary": return "Binary";
    case "Just": return `Optional<${typeName(value.fields[0])}>`;
    case "Ok": return `Result<${typeName(value.fields[0])}, ?>`;
    case "Error": return `Result<?, ${typeName(value.fields[0])}>`;
    default: return "Any";
  }
}

// intrinsic atom.from/1
export const atom_from = (text) => atom(text);

// intrinsic atom.name/1
export const atom_name = (value) => value.name;

// intrinsic io.value_type_name/1
export const io_value_type_name = typeName;

const typeWith = (name, ...args) => new Tagged("Type", [name, listOf(args), true]);

/** The type all of them are of. */
function commonType(values) {
  const [first, ...rest] = values.map(type_ofValue);
  if (!first) return typeWith("?");
  return rest.every((each) => same(each, first)) ? first : typeWith("Any");
}

// intrinsic type.ofValue/1
/** A value's type, as a value of `Type`. */
export function type_ofValue(value) {
  if (isTagged(value, "Type", 3)) return value;
  if (isList(value)) return typeWith("List", commonType(elementsOf(value)));
  if (isMap(value)) {
    return value === emptyMap ? typeWith("Map")
      : typeWith("Map", commonType(elementsOf(map_keys(value))), commonType(elementsOf(map_values(value))));
  }
  if (Array.isArray(value)) return typeWith("Tuple", ...value.map(type_ofValue));
  if (typeof value === "function") return typeWith("Function");
  if (value === atom("None")) return typeWith("Optional", typeWith("?"));
  if (isTagged(value, "Just", 1)) return typeWith("Optional", type_ofValue(value.fields[0]));
  if (isTagged(value, "Ok", 1)) return typeWith("Result", type_ofValue(value.fields[0]), typeWith("?"));
  if (isTagged(value, "Error", 1)) return typeWith("Result", typeWith("?"), type_ofValue(value.fields[0]));
  return typeWith(shapeOf(value)?.owner ?? typeName(value));
}

// intrinsic io.inspectRendered/2
export function io_inspectRendered(value, rendered) {
  say(`${rendered} : ${typeName(value)}\n`, printError);
  return value;
}

// intrinsic fun.patternMismatch/2
export const fun_patternMismatch = (where, value) =>
  fail(`${where}runtime error: pattern mismatch — got ${io_inspect_plain(value)}`);

// ── JSON ────────────────────────────────────────────────────────────────────
//
// The library reads and writes JSON in Kex too. These do the same faster, and
// give None for what they leave to it: text that is not JSON, for it says what
// is wrong and where, and values with no plain form in JSON.

/** Thrown where the text or the value is left to the library. */
const leftToLibrary = new Error("left to the library");

const jsonNumber = /-?(?:0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?/y;
const halfCharacter = /[\ud800-\udbff](?![\udc00-\udfff])|(?:[^\ud800-\udbff]|^)[\udc00-\udfff]/;

const codes = Object.fromEntries(Array.from(" \n\r\t\"\\/[]{},:tfn", (each) => [each, each.charCodeAt(0)]));

class JsonReader {
  /** @param {string} text @param {boolean} allowsComments */
  constructor(text, allowsComments) {
    this.text = text;
    this.allowsComments = allowsComments;
    this.at = 0;
  }

  document() {
    const value = this.value();
    this.skipSpace();
    if (this.at !== this.text.length) throw leftToLibrary;
    return value;
  }

  /** The code of the next character that is no space, which stays the next one. */
  skipSpace() {
    for (;;) {
      const code = this.text.charCodeAt(this.at);
      if (code === codes[" "] || code === codes["\n"] || code === codes["\r"] || code === codes["\t"]) this.at++;
      else if (code !== codes["/"] || !this.allowsComments || !this.skipComment()) return code;
    }
  }

  /** Goes past the comment that is next: whether there was one. */
  skipComment() {
    const isLine = this.text.startsWith("//", this.at);
    if (!isLine && !this.text.startsWith("/*", this.at)) return false;
    const end = this.text.indexOf(isLine ? "\n" : "*/", this.at + 2);
    if (end < 0 && !isLine) throw leftToLibrary;
    this.at = end < 0 ? this.text.length : isLine ? end : end + 2;
    return true;
  }

  /** Goes past `first` or `second`, whichever is next: whether it was `first`. */
  isFirstOf(first, second) {
    const code = this.skipSpace();
    if (code !== first && code !== second) throw leftToLibrary;
    this.at++;
    return code === first;
  }

  /** @returns {Value} */
  value() {
    switch (this.skipSpace()) {
      case codes['"']: return this.string();
      case codes["{"]: return this.object();
      case codes["["]: return this.array();
      case codes.t: return this.word("true", true);
      case codes.f: return this.word("false", false);
      case codes.n: return this.word("null", atom("JSON.Null"));
      default: return this.number();
    }
  }

  word(word, value) {
    if (!this.text.startsWith(word, this.at)) throw leftToLibrary;
    this.at += word.length;
    return value;
  }

  number() {
    jsonNumber.lastIndex = this.at;
    const found = jsonNumber.exec(this.text);
    if (!found) throw leftToLibrary;
    this.at = jsonNumber.lastIndex;
    const [written, fraction, exponent] = found;
    const number = Number(written);
    if (fraction === undefined && exponent === undefined) {
      // `-0` is the Integer 0.
      return Number.isSafeInteger(number) ? number + 0 : BigInt(written);
    }
    if (!Number.isFinite(number)) throw leftToLibrary;
    return new Float(number);
  }

  string() {
    const start = this.at++;
    let isPlain = true;
    for (;;) {
      const code = this.text.charCodeAt(this.at);
      if (code === codes['"']) break;
      // Not past the end either, where it is NaN.
      if (!(code >= 32)) throw leftToLibrary;
      isPlain &&= code !== codes["\\"];
      this.at += code === codes["\\"] ? 2 : 1;
    }
    this.at++;
    return isPlain ? this.text.slice(start + 1, this.at - 1) : unescaped(this.text.slice(start, this.at));
  }

  array() {
    this.at++;
    if (this.skipSpace() === codes["]"]) {
      this.at++;
      return nil;
    }
    const first = new Cons(this.value(), nil);
    let last = first;
    while (this.isFirstOf(codes[","], codes["]"])) last = last.tail = new Cons(this.value(), nil);
    return first;
  }

  object() {
    this.at++;
    let map = emptyMap;
    if (this.skipSpace() === codes["}"]) {
      this.at++;
      return map;
    }
    do {
      if (this.skipSpace() !== codes['"']) throw leftToLibrary;
      const key = this.string();
      this.isFirstOf(codes[":"], codes[":"]);
      // The last of two with one key stays, as in the library.
      map = map_put(map, key, this.value());
    } while (this.isFirstOf(codes[","], codes["}"]));
    return map;
  }
}

/** The text of a JSON string with escapes, its quotes included. */
function unescaped(written) {
  let text;
  try {
    text = JSON.parse(written);
  } catch {
    throw leftToLibrary;
  }
  // `"\ud800"` is half of a character, which no Kex String has.
  if (halfCharacter.test(text)) throw leftToLibrary;
  return text;
}

/** `Just` what `work` gives, or None where it leaves that to the library. */
function unlessLeft(work) {
  try {
    return just(work());
  } catch (error) {
    if (error === leftToLibrary) return atom("None");
    throw error;
  }
}

// intrinsic json.decode/1
export const json_decode = (text) => unlessLeft(() => new JsonReader(text, false).document());

// intrinsic json.decodeCommented/1
export const json_decodeCommented = (text) => unlessLeft(() => new JsonReader(text, true).document());

// What is wrong, and where: the library finds that itself.
// intrinsic json.locateError/2
export const json_locateError = () => atom("None");

function jsonKey(key) {
  if (typeof key === "string") return JSON.stringify(key);
  if (key instanceof Atom && typeName(key) === "Atom") return JSON.stringify(key.name);
  throw leftToLibrary;
}

/** @param {Value} value @returns {string} */
function jsonOf(value) {
  if (typeof value === "string") return JSON.stringify(value);
  if (isNumber(value)) return show(value);
  if (typeof value === "boolean") return String(value);
  if (value === atom("None") || value === atom("JSON.Null")) return "null";
  if (isTagged(value, "Just", 1)) return jsonOf(value.fields[0]);
  if (isList(value)) return `[${elementsOf(value).map(jsonOf).join(",")}]`;
  if (isMap(value)) {
    const fields = elementsOf(map_entries(value)).map(([key, each]) => `${jsonKey(key)}:${jsonOf(each)}`);
    return `{${fields.join(",")}}`;
  }
  // A `Type` is a record with other fields than `Type.of` tells of it.
  const names = value instanceof Tagged && value.tag !== "Type" ? shapeOf(value)?.fields : undefined;
  if (!names) throw leftToLibrary;
  return `{${names.map((name, i) => `${JSON.stringify(name)}:${jsonOf(value.fields[i])}`).join(",")}}`;
}

// intrinsic json.encode/1
export const json_encode = (value) => unlessLeft(() => jsonOf(value));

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

/** What `Mock.ENV` puts over the environment: undefined where it is not set. */
let mockedVariables = new Map();

/** What was printed since `Mock.IO.start`, or undefined without one. */
let mockedOutput;

let mocksAllowed = false;

/** The emitted code of a spec calls it, or of a program with `--allow-mocks`. */
export function allowMocks() {
  mocksAllowed = true;
}

// intrinsic test.require_mocks_allowed/1
export function test_require_mocks_allowed(what) {
  if (!mocksAllowed) {
    fail(`${what} is test-only — Mock.* runs in spec files (*.spec.kex), the REPL, or with --allow-mocks`);
  }
  return voidValue;
}

/** The program's own output, which `Mock.IO` can take instead. */
function say(text, print) {
  if (mockedOutput === undefined) print(text);
  else mockedOutput += text;
}

const printError = (text) => console.error(text.replace(/\n$/, ""));

// intrinsic io.ioMockStart/0
export function io_ioMockStart() {
  test_require_mocks_allowed("Mock.IO.start");
  mockedOutput = "";
  return voidValue;
}

// intrinsic io.ioMockStop/0
export function io_ioMockStop() {
  test_require_mocks_allowed("Mock.IO.stop");
  mockedOutput = undefined;
  return voidValue;
}

// intrinsic io.ioMockOutput/0
export function io_ioMockOutput() {
  test_require_mocks_allowed("Mock.IO.output");
  return mockedOutput ?? "";
}

// intrinsic io.ioMockClear/0
export function io_ioMockClear() {
  test_require_mocks_allowed("Mock.IO.clear");
  if (mockedOutput !== undefined) mockedOutput = "";
  return voidValue;
}

// intrinsic env.mockSet/2
export function env_mockSet(name, value) {
  test_require_mocks_allowed("Mock.ENV.set");
  mockedVariables.set(name, value);
  return voidValue;
}

// intrinsic env.mockVars/1
export function env_mockVars(entries) {
  for (const [name, value] of elementsOf(map_entries(entries))) env_mockSet(name, value);
  return voidValue;
}

// intrinsic env.mockUnset/1
export function env_mockUnset(name) {
  test_require_mocks_allowed("Mock.ENV.unset");
  mockedVariables.set(name, undefined);
  return voidValue;
}

// intrinsic env.mockClear/0
export function env_mockClear() {
  test_require_mocks_allowed("Mock.ENV.clear");
  mockedVariables.clear();
  return voidValue;
}

// intrinsic io.printLine/1
export function io_printLine(text) {
  say(show(text) + "\n", write);
  return voidValue;
}

// intrinsic io.print/1
export function io_print(text) {
  say(show(text), write);
  return voidValue;
}

// intrinsic io.env_map/0
/** The environment, which a page does not have. */
export const io_env_map = () =>
  [...Object.entries(globalThis.process?.env ?? {}), ...mockedVariables].reduce(
    (map, [name, value]) => (value === undefined ? map_delete(map, name) : map_put(map, name, value)),
    emptyMap,
  );

// intrinsic env.get/1
export const env_get = (name) => map_get(io_env_map(), name);

// intrinsic env.getWithDefault/2
export const env_getWithDefault = (name, otherwise) => map_getWithDefault(io_env_map(), name, otherwise);

// intrinsic env.has?/1
export const env_has_ = (name) => map_has_(io_env_map(), name);

// intrinsic env.keys/0
export const env_keys = () => map_keys(io_env_map());

// intrinsic env.values/0
export const env_values = () => map_values(io_env_map());

// intrinsic env.count/0
export const env_count = () => map_count(io_env_map());

// intrinsic env.entries/0
export const env_entries = () => map_entries(io_env_map());

// intrinsic env.each/1
export const env_each = (block) => list_each(env_entries(), block);

// blocks env.each/1
export const env_each$waiting = (block) => list_each$waiting(env_entries(), block);

// intrinsic io.printError/1
export function io_printError(text) {
  say(show(text) + "\n", printError);
  return voidValue;
}

/** What `System.exit` and `die` end a program with: the host is told by `start`. */
class Exit {
  /** @param {number} status @param {string} message */
  constructor(status, message) {
    this.status = status;
    this.message = message;
  }
}

// intrinsic system.exit/1
export function system_exit(status) {
  throw new Exit(Number(status), `the program ended with the status ${status}`);
}

// intrinsic system.stop/1
export const system_stop = system_exit;

// intrinsic system.die/1
export function system_die(message) {
  throw new Exit(1, `fatal: ${show(message)}`);
}

// ── Tests ───────────────────────────────────────────────────────────────────

const tests = { depth: 0, passed: 0, failed: 0, skipped: 0 };

/** What each `describe` it is in runs around its cases, the innermost last. */
const testHooks = [];

/** What a block of a test failed with, or undefined. */
function attempt(block) {
  try {
    const result = apply(block);
    return isTagged(result, "Error", 1)
      ? `.try propagated out of the test body: ${show(result.fields[0])}` : undefined;
  } catch (caught) {
    const failure = rescued(caught, false, "");
    return typeof failure === "string" ? failure : inspect(failure);
  }
}

/** Runs all of the blocks, whichever fail: the first failure. */
const attemptAll = (blocks) =>
  blocks.reduce((failure, block) => { const next = attempt(block); return failure ?? next; }, undefined);

const testLine = (text) => write(`${"  ".repeat(tests.depth)}${text}\n`);

/** Begins a `describe`: its hooks, and what ends it. */
function enterGroup(name) {
  testLine(show(name));
  tests.depth++;
  const hooks = { before: [], after: [], afterAll: [] };
  testHooks.push(hooks);
  const leave = (failure, after) => {
    testHooks.pop();
    tests.depth--;
    if (failure) throw failure;
    if (after !== undefined) fail(after);
  };
  return { hooks, leave };
}

// intrinsic test.describe/3
export function test_describe(name, block, _where) {
  const { hooks, leave } = enterGroup(name);
  const failure = attemptGroup(block, "describe body");
  leave(failure, attemptAll(hooks.afterAll.reverse()));
  return atom("None");
}

/** What a block of a group failed with, to go on after what is to run last. */
function attemptGroup(block, what) {
  try {
    const result = apply(block);
    return isTagged(result, "Error", 1)
      ? new KexError(`.try propagated out of the ${what}: ${show(result.fields[0])}`) : undefined;
  } catch (caught) {
    return caught;
  }
}

/** Begins a case: what runs around it, and what ends it. */
function enterCase(name) {
  const before = testHooks.flatMap((hooks) => hooks.before);
  const after = [...testHooks].reverse().flatMap((hooks) => [...hooks.after].reverse());
  const outerVariables = new Map(mockedVariables);
  const leave = (...failures) => {
    const failure = failures.find((each) => each !== undefined);
    mockedVariables = outerVariables;
    tests[failure === undefined ? "passed" : "failed"]++;
    const mark = failure === undefined ? `${console_Green()}✓` : `${console_Red()}✗`;
    testLine(`${mark}${console_Reset()} ${show(name)}${failure === undefined ? "" : `: ${failure}`}`);
  };
  return { before, after, leave };
}

// intrinsic test.it/3
export function test_it(name, block, _where) {
  const { before, after, leave } = enterCase(name);
  let failure;
  for (const each of [...before, block]) failure ??= attempt(each);
  leave(failure, attemptAll(after));
  return atom("None");
}

/** `attempt`, `attemptAll` and `attemptGroup`, of blocks that may wait. */
function* attempt$waiting(block) {
  const outcome = yield* settled(block);
  return attempt(() => outcome());
}

function* attemptAll$waiting(blocks) {
  let failure;
  for (const block of blocks) {
    const next = yield* attempt$waiting(block);
    failure ??= next;
  }
  return failure;
}

/** Calls the block: a function that gives what it gave, or fails as it did. */
function* settled(block) {
  try {
    const result = yield* apply$waiting(block);
    return () => result;
  } catch (caught) {
    return () => { throw caught; };
  }
}

// blocks test.describe/3
export function* test_describe$waiting(name, block, where) {
  const { hooks, leave } = enterGroup(name);
  const outcome = yield* settled(block);
  const failure = attemptGroup(() => outcome(), "describe body");
  leave(failure, yield* attemptAll$waiting(hooks.afterAll.reverse()));
  return atom("None");
}

// blocks test.it/3
export function* test_it$waiting(name, block, _where) {
  const { before, after, leave } = enterCase(name);
  let failure;
  for (const each of [...before, block]) failure ??= yield* attempt$waiting(each);
  leave(failure, yield* attemptAll$waiting(after));
  return atom("None");
}

// intrinsic test.skip/3
export function test_skip(name, reason, _where) {
  tests.skipped++;
  testLine(`? ${show(name)} (${show(reason)})`);
  return atom("None");
}

/** Adds `block` to the hooks `which` of the `describe` it is in. */
function addHook(which, scope, block) {
  const hooks = testHooks[testHooks.length - 1];
  if (!hooks) return fail(`${which} must be declared inside describe`);
  if (scope !== atom("each") && scope !== atom("all")) return fail("test hook scope must be :each or :all");
  if (scope === atom("each")) hooks[which].push(block);
  else if (which === "after") hooks.afterAll.push(block);
  else {
    const failure = attemptGroup(block, "before(:all) hook");
    if (failure) throw failure;
  }
  return voidValue;
}

// intrinsic test.before/1
export const test_before_1 = (block) => addHook("before", atom("each"), block);
// intrinsic test.before/2
export const test_before_2 = (scope, block) => addHook("before", scope, block);
// intrinsic test.after/1
export const test_after_1 = (block) => addHook("after", atom("each"), block);
// intrinsic test.after/2
export const test_after_2 = (scope, block) => addHook("after", scope, block);

// intrinsic test.assert_at/2
export const test_assert_at_2 = (holds, _where) => isTruthy(holds) || fail("assertion failed");

// intrinsic test.assert_at/3
export const test_assert_at_3 = (holds, message, _where) =>
  isTruthy(holds) || fail(`assertion failed: ${show(message)}`);

// intrinsic test.maybe_print_summary/0
/** What the cases came to, if there were any; a failed one fails the program. */
export function test_maybe_print_summary() {
  const { passed, failed, skipped } = tests;
  if (passed + failed + skipped === 0) return voidValue;
  write(`\n${passed} passed, ${failed} failed${skipped > 0 ? `, ${skipped} skipped` : ""}\n`);
  if (failed > 0) throw new Exit(1, `${failed} failed`);
  return voidValue;
}

// ── Processes ───────────────────────────────────────────────────────────────
//
// They take turns on one thread: each runs until it waits for a message or a
// time, which a `yield` says, and `run` goes on with the next. While all wait,
// the thread is the host's. Values never change, so a message is not copied.

class Process {
  /** @param {number} number @param {() => Generator} body */
  constructor(number, body) {
    this.number = number;
    this.steps = body();
    /** @type {Value[]} the messages in the order they came */
    this.messages = [];
    // Which of them a `receive` looks at, and when it gives up.
    this.looked = 0;
    this.deadline = Infinity;
    this.isReady = false;
    this.hasEnded = false;
    // What it is waiting for, if that is a time.
    this.alarm = undefined;
    // What the runtime keeps for it while others run.
    this.place = "";
    this.variables = new Map();
    // What is told of its end.
    /** @type {((cause: Value) => void)[]} */
    this.atEnd = [];
    /** @type {Set<Process>} */
    this.links = new Set();
    /** @type {Server | undefined} */
    this.server = undefined;
    /** @type {Supervisor | undefined} */
    this.supervisor = undefined;
    // Whose reply this waits for, to its call of this number.
    /** @type {Process | undefined} */
    this.asked = undefined;
    this.calls = 0;
    this.reply = undefined;
  }
}

/** What a process that ends itself leaves its body with. */
class Ended {}

class ProcessValue extends Tagged {
  /** @param {Process} process */
  constructor(process) {
    super("Process", [process.number]);
    this.process = process;
  }
}

/** @param {Value} value */
export const isProcess = (value) => value instanceof ProcessValue;

/** @param {Value} value */
export const isReference = (value) => isTagged(value, "Reference", 1);

let processCount = 0;
let referenceCount = 0;

const newReference = () => new Tagged("Reference", [++referenceCount]);

/** The process that runs, or none before the program starts. */
let running;
/** @type {Process[]} */
let ready = [];
/** What happens at a time, the soonest first. @type {{ time: number, act: () => void }[]} */
const alarms = [];
let hasCrashed = false;

const now = () => performance.now();
const normally = atom("normal");

function setAlarm(time, act) {
  const alarm = { time, act };
  let at = alarms.length;
  while (at > 0 && alarms[at - 1].time > time) at--;
  alarms.splice(at, 0, alarm);
  return alarm;
}

function clearAlarm(alarm) {
  const at = alarms.indexOf(alarm);
  if (at >= 0) alarms.splice(at, 1);
}

function makeReady(process) {
  if (process.isReady || process.hasEnded) return;
  if (process.alarm) clearAlarm(process.alarm);
  process.alarm = undefined;
  process.isReady = true;
  ready.push(process);
}

/** Lets the others run until something makes this process ready, or it is `time`. */
function* waitUntil(time) {
  const process = running;
  if (time !== Infinity) process.alarm = setAlarm(time, () => makeReady(process));
  yield;
}

function* giveTurn() {
  makeReady(running);
  yield;
}

function startProcess(body) {
  const process = new Process(processCount++, body);
  makeReady(process);
  return process;
}

/** Ends a process, and tells those that wait for that. `cause` is `:normal`, or what ended it. */
function end(process, cause) {
  if (process.hasEnded) return;
  if (process.alarm) clearAlarm(process.alarm);
  process.hasEnded = true;
  process.messages = [];
  const told = cause === atom("kill") ? atom("killed") : cause;
  for (const tell of process.atEnd) tell(told);
  for (const linked of process.links) {
    linked.links.delete(process);
    endLinked(linked, told, process);
  }
}

/** What the end of a process does to one it is linked to: nothing if it ended normally. */
function endLinked(process, cause, ended) {
  if (process.hasEnded) return;
  if (process.supervisor) deliver(process, [atom("EXIT"), new ProcessValue(ended), cause]);
  else if (cause === normally || process.server?.isStopping) return;
  else if (process.number !== 0) end(process, cause);
  else throw new Exit(1, hasCrashed ? "" : `Error: a process linked to this one ended: ${show(cause)}`);
}

/** Leaves the body of the running process if what it did ended it. */
function leaveIfEnded() {
  if (running.hasEnded) throw new Ended();
}

/** What a process failed with, as it is printed. */
function messageOf(caught) {
  const ended = caught instanceof TryFailure
    ? new KexError(`.try failed with no rescue handler: ${show(caught.value)}`) : caught;
  return rescued(ended, false, "");
}

function reportCrash(message) {
  if (pending !== "") {
    writeLine(pending);
    pending = "";
  }
  hasCrashed = true;
  console.error(`Error: ${message}`);
}

/** The body of a process that is not a server. `tell` is given how it ended. */
const bodyOf = (block, tell) => function* () {
  let outcome;
  let cause = normally;
  try {
    outcome = new Tagged("Ok", [yield* apply$waiting(block)]);
  } catch (caught) {
    if (caught instanceof Exit) throw caught;
    if (caught instanceof Ended) return normally;
    cause = messageOf(caught);
    reportCrash(cause);
    outcome = new Tagged("Error", [[atom("exit"), [cause, nil]]]);
  }
  tell?.(outcome);
  return cause;
};

/** How long `run` keeps the thread while there is something to do. */
const kTurn = 50;

/** Goes on with the processes that are ready, and comes back for those that wait. */
function run() {
  try {
    const until = now() + kTurn;
    for (;;) {
      while (alarms.length > 0 && alarms[0].time <= now()) alarms.shift().act();
      if (ready.length === 0) break;
      if (now() > until) return void setTimeout(run, 0);
      const turn = ready;
      ready = [];
      for (const process of turn) {
        process.isReady = false;
        if (process.hasEnded) continue;
        running = process;
        place = process.place;
        mockedVariables = process.variables;
        const { done, value } = process.steps.next();
        process.place = place;
        process.variables = mockedVariables;
        if (done && process.number === 0) return finish();
        if (done) end(process, value);
      }
    }
    if (alarms.length > 0) return void setTimeout(run, Math.min(Math.max(alarms[0].time - now(), 0), 2 ** 31 - 1));
    // All wait for a message, which none is there to send.
    finish(new Exit(1, hasCrashed ? "" : "Error: deadlock: no process is runnable"));
  } catch (caught) {
    finish(caught);
  }
}

/** The end of the program, and of its processes, with what ended it unless that was `main`'s. */
function finish(ended) {
  ready = [];
  alarms.length = 0;
  try {
    if (ended === undefined) return;
    if (!(ended instanceof Exit)) {
      const message = messageOf(ended);
      if (!globalThis.process) throw new KexError(message);
      ended = new Exit(1, `Error: ${message}`);
    }
    if (globalThis.process) {
      if (/^(fatal|Error): /.test(ended.message)) console.error(ended.message);
      process.exitCode = ended.status;
    } else if (ended.status !== 0) fail(ended.message || "a process of the program failed");
  } finally {
    if (pending !== "") {
      writeLine(pending);
      pending = "";
    }
  }
}

/** Runs a program's `main`, with its arguments if it takes them; a page gives none. */
export function start(main) {
  const args = main.length === 1 ? [listOf(globalThis.process?.argv.slice(2) ?? [])] : [];
  const first = startProcess(() => called(main, ...args));
  first.variables = mockedVariables;
  run();
}

/** @param {Value} value @returns {Process} */
const processOf = (value) => (value instanceof ProcessValue ? value.process : fail("not a process"));

/** @param {Process} process @param {Value} message */
function deliver(process, message) {
  if (process.hasEnded) return;
  process.messages.push(message);
  if (process !== running) makeReady(process);
}

// intrinsic value.spawn/1
// keeps value.spawn/1
export const value_spawn = (block) => new ProcessValue(startProcess(bodyOf(block)));

// intrinsic process.self/0
export const process_self = () => new ProcessValue(running);

// intrinsic process.send/2
export function process_send(process, message) {
  deliver(processOf(process), message);
  return voidValue;
}

// intrinsic process.sendFrom/2
export const process_sendFrom = (process, message) => process_send(process, [process_self(), message]);

// intrinsic process.alive?/1
export const process_alive_ = (process) => !processOf(process).hasEnded;

// intrinsic process.exit/2
export function process_exit(value, reason) {
  const process = processOf(value);
  if (process.number === 0) throw new Exit(1, "");
  if (reason !== atom("kill")) {
    // A server that has to be told of its end ends by itself, or is killed.
    if (process.server?.isStopping) return true;
    // A supervisor ends its children first, for the one that started it.
    if (process.supervisor) {
      deliver(process, [atom("EXIT"), process_self(), reason]);
      return true;
    }
  }
  end(process, reason);
  leaveIfEnded();
  return true;
}

// intrinsic process.link/1
export function process_link(value) {
  const other = processOf(value);
  if (other.hasEnded) endLinked(running, atom("noproc"), other);
  else if (other !== running) {
    other.links.add(running);
    running.links.add(other);
  }
  leaveIfEnded();
  return voidValue;
}

// intrinsic process.unlink/1
export function process_unlink(value) {
  processOf(value).links.delete(running);
  running.links.delete(processOf(value));
  return voidValue;
}

/** Has `tell` no longer called at the end of a process. */
function forget(process, tell) {
  if (!process.hasEnded) process.atEnd = process.atEnd.filter((each) => each !== tell);
}

/** What ends each monitor, by the number of its reference. @type {Map<number, () => void>} */
const monitors = new Map();

// intrinsic process.monitor/1
/** Sends this process `(:DOWN, reference, :process, process, cause)` at the end of another. */
export function process_monitor(value) {
  const watcher = running;
  const watched = processOf(value);
  const reference = newReference();
  const [number] = reference.fields;
  const tell = (cause) => {
    monitors.delete(number);
    deliver(watcher, [atom("DOWN"), reference, atom("process"), value, cause]);
  };
  if (watched.hasEnded) tell(atom("noproc"));
  else {
    watched.atEnd.push(tell);
    monitors.set(number, () => forget(watched, tell));
  }
  return reference;
}

// intrinsic process.demonitor/1
export function process_demonitor(reference) {
  const [number] = reference.fields;
  monitors.get(number)?.();
  monitors.delete(number);
  return voidValue;
}

let namedProcesses = emptyMap;

// intrinsic process.register/2
export function process_register(process, name) {
  processOf(process);
  namedProcesses = map_put(namedProcesses, name, process);
  return true;
}

// intrinsic process.whereIs/1
export function process_whereIs(name) {
  const process = map_getWithDefault(namedProcesses, name, atom("None"));
  return process === atom("None") || process.process.hasEnded ? atom("None") : just(process);
}

// intrinsic time.timeout_ms/1
/** A span as the milliseconds it takes, rounded up, or `:infinity`. */
export function time_timeout_ms(span) {
  return isTagged(span, "Measure", 3) ? Math.max(Math.ceil(Number(span.fields[0]) / 1e6), 0) : span;
}

function timeAfter(span) {
  const milliseconds = time_timeout_ms(span);
  return milliseconds === atom("infinity") ? Infinity : now() + Math.max(Number(milliseconds), 0);
}

// intrinsic process.expect/1
/** A `receive` begins, which waits this long. */
export function process_expect(timeout) {
  running.looked = 0;
  running.deadline = timeAfter(timeout);
  return voidValue;
}

// intrinsic process.hasMessage/0
// waits process.hasMessage/0
/** Waits for a message to look at: false once the time is up. */
export function* process_hasMessage() {
  let isLate = false;
  while (running.looked >= running.messages.length) {
    if (isLate) return false;
    isLate = now() >= running.deadline;
    // One that only asks lets the others run too, which may send it one.
    yield* isLate ? giveTurn() : waitUntil(running.deadline);
  }
  return true;
}

// intrinsic process.message/0
export const process_message = () => running.messages[running.looked];

// intrinsic process.skip/0
export function process_skip() {
  running.looked++;
  return voidValue;
}

// intrinsic process.take/0
export function process_take() {
  running.messages.splice(running.looked, 1);
  running.looked = 0;
  return voidValue;
}

// intrinsic task.sleep/1
// waits task.sleep/1
export function* task_sleep(span) {
  const until = timeAfter(span);
  do yield* waitUntil(until); while (now() < until);
  return voidValue;
}

// intrinsic task.start/1
// keeps task.start/1
/** The task: what tells its end from another's, and its process. */
export function task_start(block) {
  const owner = running;
  const reference = newReference();
  const tell = (outcome) => deliver(owner, [atom("kex_task_done"), reference, outcome]);
  return [reference, new ProcessValue(startProcess(bodyOf(block, tell)))];
}

// intrinsic process.await/2
// waits process.await/2
export function* process_await(task, timeout) {
  process_expect(timeout);
  while (yield* process_hasMessage()) {
    const message = process_message();
    if (isTuple(message, 3) && message[0] === atom("kex_task_done") && same(message[1], task[0])) {
      process_take();
      return message[2];
    }
    process_skip();
  }
  return new Tagged("Error", [atom("timeout")]);
}

// intrinsic task.awaitAll/1
// waits task.awaitAll/1
export function* task_awaitAll(tasks) {
  const results = [];
  for (const task of elementsOf(tasks)) results.push(yield* process_await(task, atom("infinity")));
  return listOf(results);
}

// ── Servers ─────────────────────────────────────────────────────────────────
//
// A server is a process with a state. Its mailbox holds functions, which the
// runtime puts there, each for one message: it says whether the server goes on,
// with `undefined`, or why it ends.

class Server {
  constructor(process, state, slots, hooks, context) {
    this.process = process;
    this.state = state;
    this.slots = slots;
    this.hooks = hooks;
    this.context = context;
    // Whose call it is at.
    this.sender = atom("None");
    this.hasStarted = false;
    // Whether it has to be told of its end.
    this.isStopping = false;
  }

  *hook(name, cause) {
    return yield* apply$waiting(this.hooks, atom(name), this.state, cause, this.context);
  }

  /** Runs the slot for `request`, and keeps the state it leaves. */
  *slot(request) {
    const outcome = yield* apply$waiting(this.slots, request, this.state, this.context);
    // One left by a failing `.try` gives that failure, and changes nothing.
    if (!isTuple(outcome, 3)) return undefined;
    this.state = outcome[2];
    return outcome;
  }

  *answer(sender, request) {
    this.sender = sender;
    const outcome = yield* this.slot(request);
    this.sender = atom("None");
    if (!outcome) return fail("this slot gave no reply");
    const [kind, value] = outcome;
    if (kind === atom("kex_slot")) process_reply(sender, value);
    else if (isTagged(value, "Answer", 1)) process_reply(sender, value.fields[0]);
    else if (isTagged(value, "Conclude", 1)) {
      yield* this.hook("stopping", atom("Concluded"));
      process_reply(sender, value.fields[0]);
      return normally;
    }
    return undefined;
  }

  *take(request) {
    const outcome = yield* this.slot(request);
    if (outcome?.[0] !== atom("kex_async_stop") || outcome[1] !== atom("Done")) return undefined;
    yield* this.hook("stopping", atom("Concluded"));
    return normally;
  }

  *serve(starter) {
    const started = yield* this.hook("starting", atom("None"));
    if (isTuple(started, 3)) this.state = started[2];
    this.isStopping = (yield* this.hook("stopping?", atom("None"))) === true;
    this.hasStarted = true;
    makeReady(starter);
    for (;;) {
      process_expect(atom("infinity"));
      yield* process_hasMessage();
      const message = process_message();
      process_take();
      const cause = typeof message === "function" ? yield* message(this) : undefined;
      if (cause !== undefined) return cause;
    }
  }

  /** All it does: `serve`, and `stopping` after a crash. */
  *run(starter) {
    try {
      return yield* this.serve(starter);
    } catch (caught) {
      if (caught instanceof Exit) throw caught;
      if (caught instanceof Ended) return normally;
      const message = messageOf(caught);
      // One that does not start fails in the process that starts it.
      if (!this.hasStarted) return message;
      reportCrash(message);
      const server = this;
      yield* settled(function* () { yield* server.hook("stopping", crashed(message)); });
      return message;
    }
  }
}

const crashed = (message) => new Tagged("Crashed", [new Tagged("Crash", [message])]);

const casting = (request) => (server) => server.take(request);

const stopping = (cause) => function* (server) {
  const why = cause === normally ? atom("Concluded") : cause === atom("shutdown") ? atom("Shutdown") : crashed(show(cause));
  yield* server.hook("stopping", why);
  return cause;
};

/** The servers a supervisor registered, each by its type's name and its own. */
let registeredServers = emptyMap;

/** What a name with no server behind it is taken for. */
const noProcess = new Process(-1, function* () {});
noProcess.hasEnded = true;

function serverOf(server) {
  if (!isTagged(server, "Server", 2)) return fail("not a server");
  const [who] = server.fields;
  if (isProcess(who)) return processOf(who);
  const found = map_getWithDefault(registeredServers, who, atom("None"));
  return isProcess(found) ? processOf(found) : noProcess;
}

// intrinsic process.serverOf/2
/** A handle on the server that is registered by a name whenever it is used. */
export const process_serverOf = (type, name) => new Tagged("Server", [[type, name], 5000]);

// intrinsic value.get/1
/** What a slot asks for: whose call it is at. */
export const value_get = (_name) => running.server?.sender ?? atom("None");

// intrinsic process.serve/4
// waits process.serve/4
// keeps process.serve/4
export function* process_serve(state, slots, hooks, context) {
  const starter = running;
  const process = startProcess(function* () { return yield* server.run(starter); });
  const server = new Server(process, state, slots, hooks, context);
  process.server = server;
  let failure;
  const onEnd = (cause) => {
    failure = cause;
    makeReady(starter);
  };
  process.atEnd.push(onEnd);
  while (!server.hasStarted && !process.hasEnded) yield* waitUntil(Infinity);
  if (!server.hasStarted) return fail(show(failure));
  forget(process, onEnd);
  // It ends with the crash of what started it, and one that has to be told of
  // its end with any end.
  starter.atEnd.push((cause) => {
    if (process.hasEnded) return;
    if (server.isStopping) deliver(process, stopping(cause));
    else if (cause !== normally) end(process, cause);
  });
  return new Tagged("Server", [new ProcessValue(process), 5000]);
}

const failedCall = (why) => new Tagged("Error", [atom(`MessageError.${why}`)]);

// intrinsic process.server_call/4
// waits process.server_call/4
export function* process_server_call(server, slot, args, timeout) {
  const asked = serverOf(server);
  const caller = running;
  if (asked.hasEnded) return failedCall("NoProcess");
  if (asked === caller) return failedCall("ServerCrashed");
  const number = ++caller.calls;
  caller.asked = asked;
  const onEnd = () => {
    if (caller.calls === number && caller.asked) replyTo(caller, failedCall("ServerCrashed"));
  };
  asked.atEnd.push(onEnd);
  const sender = new Tagged("Sender", [[new ProcessValue(caller), number]]);
  deliver(asked, (at) => at.answer(sender, [slot, ...elementsOf(args)]));
  const until = timeAfter(timeout === atom("default") ? server.fields[1] : timeout);
  while (caller.asked && now() < until) yield* waitUntil(until);
  forget(asked, onEnd);
  if (!caller.asked) return caller.reply;
  // A reply that comes after this is not its any more.
  caller.asked = undefined;
  return failedCall("Timeout");
}

function replyTo(process, reply) {
  process.asked = undefined;
  process.reply = reply;
  makeReady(process);
}

// intrinsic process.reply/2
export function process_reply(sender, value) {
  const [{ process }, number] = sender.fields[0];
  if (!process.hasEnded && process.asked && process.calls === number) replyTo(process, new Tagged("Ok", [value]));
  return voidValue;
}

// intrinsic process.server_cast/3
export function process_server_cast(server, slot, args) {
  deliver(serverOf(server), casting([slot, ...elementsOf(args)]));
  return voidValue;
}

// intrinsic process.flatten_slot/1
/** Of a slot that can refuse, a reply in one level. */
export function process_flatten_slot(reply) {
  const [value] = reply.fields;
  if (reply.tag === "Error") return new Tagged("Error", [new Tagged("SlotError.Failed", [value])]);
  return value.tag === "Error" ? new Tagged("Error", [new Tagged("SlotError.Refused", value.fields)]) : value;
}

// intrinsic process.serverProcess/1
export const process_serverProcess = (server) => new ProcessValue(serverOf(server));

// intrinsic process.delivery/2
/** A message on its way to a server. */
export const process_delivery = (server, message) =>
  new Tagged("Delivery", [[process_serverProcess(server), message]]);

// intrinsic process.deliver/1
export function process_deliver(delivery) {
  const [process, message] = delivery.fields[0];
  deliver(processOf(process), casting(message));
  return voidValue;
}

// intrinsic process.mockTimer/1
export const process_mockTimer = (number) => new Tagged("Timer", [number]);

// intrinsic process.timerId/1
export const process_timerId = (timer) => timer.fields[0];

/** The alarm of each timer that has not rung, by a number below zero, where no timer of a test's is. */
const timers = new Map();
let timerCount = 0;

// intrinsic process.sendAfter/2
export function process_sendAfter(milliseconds, delivery) {
  const number = --timerCount;
  timers.set(number, setAlarm(timeAfter(milliseconds), () => {
    timers.delete(number);
    process_deliver(delivery);
    makeReady(processOf(delivery.fields[0][0]));
  }));
  return process_mockTimer(number);
}

// intrinsic process.cancelTimer/1
export function process_cancelTimer(timer) {
  clearAlarm(timers.get(timer.fields[0]));
  timers.delete(timer.fields[0]);
  return voidValue;
}

/** What each watch tells of, by its number. */
const watches = new Map();
let watchCount = 0;

// intrinsic process.watch/3
/** Has the server that is running get `message` at the end of a process. */
export function process_watch(_server, value, message) {
  const number = ++watchCount;
  const watcher = running;
  const watched = processOf(value);
  watches.set(number, message);
  const tell = () => deliver(watcher, function* (server) {
    return watches.delete(number) ? yield* server.take(message) : undefined;
  });
  if (watched.hasEnded) tell();
  else watched.atEnd.push(tell);
  return new Tagged("Watch", [number]);
}

// intrinsic process.watchSender/3
export const process_watchSender = (server, sender, message) => process_watch(server, sender.fields[0][0], message);

// intrinsic process.unwatch/1
export function process_unwatch(watch) {
  watches.delete(watch.fields[0]);
  return voidValue;
}

// ── Supervisors ─────────────────────────────────────────────────────────────
//
// A supervisor is a process that is linked to its children. Its mailbox gets
// `(:EXIT, process, cause)` at the end of each, and of what started it.

/** How many restarts it may take in how long, and how long a child may take to end. */
const kRestarts = 10;
const kRestartsWithin = 60_000;
const kShutdown = 5000;

class Supervisor {
  /** @param {Process} starter @param {Value} strategy @param {Value} children */
  constructor(starter, strategy, children) {
    this.starter = starter;
    this.strategy = strategy;
    /** @type {{ start: Value, process: Process | undefined }[]} */
    this.children = elementsOf(children).map(([, start]) => ({ start, process: undefined }));
    this.restarts = [];
    this.hasStarted = false;
  }

  /** Starts children in order. Returns the one that did not start, and why. */
  *startAll(children) {
    for (const child of children) {
      try {
        const value = yield* apply$waiting(child.start);
        child.process = processOf(value);
        process_link(value);
      } catch (caught) {
        if (caught instanceof Exit || caught instanceof Ended) throw caught;
        return { child, message: messageOf(caught) };
      }
    }
    return undefined;
  }

  /** Ends children, the last first. */
  *stopAll(children) {
    for (const child of [...children].reverse()) {
      const { process } = child;
      child.process = undefined;
      if (process && !process.hasEnded) yield* this.stop(process);
    }
  }

  *stop(process) {
    const supervisor = running;
    const shutdown = atom("shutdown");
    process_unlink(new ProcessValue(process));
    if (process.server?.isStopping) deliver(process, stopping(shutdown));
    else if (process.supervisor) deliver(process, [atom("EXIT"), process_self(), shutdown]);
    else return end(process, shutdown);
    process.atEnd.push(() => makeReady(supervisor));
    const until = process.supervisor ? Infinity : now() + kShutdown;
    while (!process.hasEnded && now() < until) yield* waitUntil(until);
    return end(process, atom("kill"));
  }

  /** Starts a child that ended again, and those its end concerns. False if that is too often. */
  *restart(child) {
    for (;;) {
      this.restarts = this.restarts.filter((time) => time > now() - kRestartsWithin);
      if (this.restarts.push(now()) > kRestarts) return false;
      const concerned = this.strategy === atom("only_crashed") ? [child]
        : this.strategy === atom("all") ? this.children
        : this.children.slice(this.children.indexOf(child));
      yield* this.stopAll(concerned);
      const failed = yield* this.startAll(concerned);
      if (!failed) return true;
      reportCrash(failed.message);
      child = failed.child;
    }
  }

  /** All it does. Returns why it ended. */
  *run() {
    const failed = yield* this.startAll(this.children);
    if (failed) {
      yield* this.stopAll(this.children);
      // Its starter is given the failure, and does not end with it.
      process_unlink(new ProcessValue(this.starter));
      return failed.message;
    }
    this.hasStarted = true;
    makeReady(this.starter);
    for (;;) {
      process_expect(atom("infinity"));
      yield* process_hasMessage();
      const message = process_message();
      process_take();
      if (!isTuple(message, 3) || message[0] !== atom("EXIT") || !isProcess(message[1])) continue;
      const ended = message[1].process;
      const child = this.children.find((each) => each.process === ended);
      if (!child && ended !== this.starter) continue;
      if (child && (yield* this.restart(child))) continue;
      yield* this.stopAll(this.children);
      return child ? atom("shutdown") : message[2];
    }
  }
}

const strategies = ["only_crashed", "all", "crashed_and_newer"].map(atom);

function* startSupervisor(strategy, children) {
  if (!strategies.includes(strategy)) {
    return new Tagged("Error", [`unknown restart strategy ${show(strategy)}`]);
  }
  const starter = running;
  const supervisor = new Supervisor(starter, strategy, children);
  const process = startProcess(() => supervisor.run());
  process.supervisor = supervisor;
  let failure;
  const onEnd = (cause) => {
    failure = cause;
    makeReady(starter);
  };
  process.atEnd.push(onEnd);
  const value = new ProcessValue(process);
  process_link(value);
  while (!supervisor.hasStarted && !process.hasEnded) yield* waitUntil(Infinity);
  if (!supervisor.hasStarted) return new Tagged("Error", [failure]);
  forget(process, onEnd);
  return new Tagged("Ok", [value]);
}

// intrinsic supervisor.start/2
// waits supervisor.start/2
// keeps supervisor.start/2
/** The children are a list, or a block that gives one. */
export function* supervisor_start(strategy, children) {
  return yield* startSupervisor(
    strategy, typeof children === "function" ? yield* apply$waiting(children) : children);
}

/** A supervisor as a child: its start gives its process, or fails. */
const nested = (strategy, children) => [atom("supervisor"), function* () {
  const started = yield* startSupervisor(strategy, children);
  return started.tag === "Ok" ? started.fields[0] : fail(show(started.fields[0]));
}];

// intrinsic supervisor.nested/2
export const supervisor_nested = (strategy, children) =>
  nested(strategy, typeof children === "function" ? apply(children) : children);

// blocks supervisor.nested/2
export function* supervisor_nested$waiting(strategy, children) {
  return nested(strategy, typeof children === "function" ? yield* apply$waiting(children) : children);
}

// intrinsic supervisor.worker/1
// keeps supervisor.worker/1
export const supervisor_worker = (start) => [atom("worker"), start];

// intrinsic supervisor.register/3
// keeps supervisor.register/3
/** A server as a child, which has its name again after each start. */
export const supervisor_register = (type, name, start) => [atom("worker"), function* () {
  const [process] = (yield* apply$waiting(start)).fields;
  registeredServers = map_put(registeredServers, [type.fields[0], name], process);
  return process;
}];

/** What all processes see, by the name it has. */
let shared = emptyMap;

// intrinsic shared.named/1
export const shared_named = (name) => new Tagged("Shared", [name]);

// intrinsic shared.put/2
export function shared_put(at, value) {
  shared = map_put(shared, at.fields[0], value);
  return voidValue;
}

// intrinsic shared.get/1
export const shared_get = (at) => map_get(shared, at.fields[0]);

// intrinsic shared.delete/1
export function shared_delete(at) {
  shared = map_delete(shared, at.fields[0]);
  return voidValue;
}
