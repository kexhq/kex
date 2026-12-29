// Thin wrapper around the wasm REPL bindings (src/wasm_repl.cxx in the main
// repo) for consumption as an npm package — this is what kex.run imports to
// embed the interpreter. At publish time, the "prepack" build step (see
// ../README.md) copies this file into dist/ alongside the built
// kex_repl_wasm.js/.wasm/.data, so everything resolves relative to this same
// directory at runtime (works in both Node and a bundler, since it's plain
// import.meta.url-relative resolution, no cwd-dependent paths).
import createKexReplModule from "./kex_repl_wasm.js";

// The compiler counts columns and offsets in bytes of UTF-8, JavaScript in
// UTF-16 units: after an `á` or an emoji the two differ.
const fromBytes = (source) => {
  const bytes = new TextEncoder().encode(source);
  const decoder = new TextDecoder();
  const units = (from, to) => decoder.decode(bytes.subarray(from, to)).length;
  const lineStarts = [0];
  bytes.forEach((byte, at) => {
    if (byte === 10) lineStarts.push(at + 1);
  });
  const column = (line, col) => {
    const start = lineStarts[line - 1];
    return start === undefined ? col : units(start, start + col - 1) + 1;
  };
  const place = ({ start_offset, end_offset, end_line, end_column, line, column: col, ...rest }) => ({
    ...rest,
    line,
    column: column(line, col),
    ...(end_line === undefined ? {} : { endLine: end_line, endColumn: column(end_line, end_column) }),
    ...(start_offset === undefined
      ? {}
      : { startOffset: units(0, start_offset), endOffset: units(0, end_offset) }),
  });
  return place;
};

// Private fields keep the raw Emscripten Module and the C-side session
// pointer out of the public API entirely — callers only ever see eval/
// complete/destroy, never the ccall plumbing underneath.
//
// Every call into the wasm module is asynchronous and returns a Promise. It
// goes through ccall's {async: true}, whose promise resolves with the C
// function's own return value once Asyncify has rewound it. The interpreter
// runs Kex code on fibers, and each fiber switch unwinds the wasm stack back
// to JS: a synchronous ccall would get the unwind's value instead, which is how
// 0.4.0-rc.3 to rc.6 got a session of 0. See src/wasm_repl.cxx's `settled`.
export class Kex {
  #module;
  #session;
  #destroyed = false;
  // Asyncify runs one asynchronous call at a time: a second one started while
  // the first is suspended (an eval whose process waits) corrupts both. Calls
  // on a session therefore run one after another, in the order they were made.
  #queue = Promise.resolve();

  // Not called directly — use Kex.create(), since standing up the wasm
  // module is inherently async and a constructor can't await.
  constructor(module, session) {
    this.#module = module;
    this.#session = session;
  }

  /** Creates a new, independent Kex REPL session backed by the wasm interpreter. */
  static async create(moduleOptions = {}) {
    const module = await createKexReplModule({
      // In Node, the preload-file package (kex_repl_wasm.data) is fetched
      // via a plain fs.readFileSync(path) call, which doesn't accept a
      // file:// URL string — only a real filesystem path. url.pathname
      // (not .href) gives that directly on POSIX. In a browser this needs
      // an actual URL for fetch(), hence .href there instead.
      locateFile: (path) => {
        const url = new URL(path, import.meta.url);
        return typeof window === "undefined" ? url.pathname : url.href;
      },
      ...moduleOptions,
    });
    const session = await module.ccall("kex_repl_create", "number", [], [], { async: true });
    if (!session) throw new Error("the Kex wasm module did not create a session");
    return new Kex(module, session);
  }

  // One call into the module, after the ones before it.
  #call(name, returnType, argTypes, args) {
    if (this.#destroyed) {
      return Promise.reject(new Error("this Kex session has already been destroyed"));
    }
    const result = this.#queue.then(() =>
      this.#module.ccall(name, returnType, argTypes, args, { async: true }));
    this.#queue = result.catch(() => {});
    return result;
  }

  /**
   * Evaluates one chunk of Kex source against this session's persistent
   * interpreter state. State (`let`/`var` bindings, spawned processes)
   * persists across calls on the same session, like a real REPL.
   *
   * Multi-line `do ... end` blocks must be accumulated into one string by
   * the caller before calling eval — see web/index.html in the main repo
   * for the exact `countBlocks()` logic the real REPL uses.
   *
   * The returned string already contains ANSI color escape codes (matching
   * the native CLI's REPL exactly) — render it through a real terminal
   * emulator (e.g. xterm.js) rather than stripping them, unless you
   * specifically want plain text.
   */
  eval(source) {
    return this.#call("kex_repl_eval", "string", ["number", "string"], [this.#session, source]);
  }

  /**
   * Checks a whole program without running it, as `kex -C` does, and
   * resolves to its errors and warnings: an empty list when there are none.
   * What this session has evaluated is not seen, and does not change.
   */
  async check(source) {
    const json = await this.#call(
      "kex_repl_check", "string", ["number", "string"], [this.#session, source]);
    const place = fromBytes(source);
    return JSON.parse(json).map(({ labels, notes, ...diagnostic }) => ({
      ...place(diagnostic),
      ...(labels ? { labels: labels.map(place) } : {}),
      ...(notes ? { notes: notes.map(place) } : {}),
    }));
  }

  /**
   * Tab completion, reusing the same logic the native REPL's readline
   * integration uses. `line` is the current input line, `start` is the
   * index where the word under the cursor begins, `text` is that word
   * itself. Resolves to the list of completions (already rewritten to what
   * should be inserted in place of `text`).
   */
  async complete(line, start, text) {
    const raw = await this.#call(
      "kex_repl_complete", "string",
      ["number", "string", "number", "string"],
      [this.#session, line, start, text]);
    return raw.split("\n").filter((m) => m.length > 0);
  }

  /**
   * Frees this session's underlying interpreter state, after the calls
   * already made on it. Safe to call more than once.
   */
  async destroy() {
    if (this.#destroyed) return;
    const done = this.#call("kex_repl_destroy", null, ["number"], [this.#session]);
    this.#destroyed = true;
    await done;
  }

  /** The REPL banner with version info, matching the native CLI exactly. */
  banner() {
    return this.#call("kex_repl_banner", "string", [], []);
  }

  /** Kex version string (e.g. "0.2.0"). */
  version() {
    return this.#call("kex_version", "string", [], []);
  }
}
